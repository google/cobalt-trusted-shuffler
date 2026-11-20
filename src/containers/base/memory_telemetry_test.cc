// Copyright 2026 Google LLC.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "src/containers/base/memory_telemetry.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "cc/crypto/client_encryptor.h"
#include "cc/crypto/encryption_key.h"
#include "containers/fns/confidential_transform_server.h"
#include "containers/fns/fn.h"
#include "containers/fns/fn_factory.h"
#include "containers/session.h"
#include "fcp/protos/confidentialcompute/confidential_transform.pb.h"
#include "fcp/protos/confidentialcompute/kms.pb.h"
#include "gmock/gmock.h"
#include "google/protobuf/any.pb.h"
#include "grpcpp/client_context.h"
#include "grpcpp/create_channel.h"
#include "grpcpp/security/credentials.h"
#include "grpcpp/security/server_credentials.h"
#include "grpcpp/server.h"
#include "grpcpp/server_builder.h"
#include "grpcpp/support/status.h"
#include "gtest/gtest.h"
#include "proto/crypto/crypto.pb.h"
#include "src/containers/base/counter_names.h"
#include "src/testing/fake_context.h"
#include "src/testing/fake_keys.h"

namespace cobalt::trusted_shuffler {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::cobalt::trusted_shuffler::testing::FakeContext;
using ::cobalt::trusted_shuffler::testing::FakeFnContext;
using ::confidential_federated_compute::Session;
using ::confidential_federated_compute::fns::Fn;
using ::confidential_federated_compute::fns::FnConfidentialTransform;
using ::confidential_federated_compute::fns::FnFactory;
using ::confidential_federated_compute::fns::FnFactoryProvider;
using ::confidential_federated_compute::fns::WriteConfigurationMap;
using ::fcp::confidentialcompute::AuthorizeConfidentialTransformResponse;
using ::fcp::confidentialcompute::BlobMetadata;
using ::fcp::confidentialcompute::CommitRequest;
using ::fcp::confidentialcompute::CommitResponse;
using ::fcp::confidentialcompute::ConfidentialTransform;
using ::fcp::confidentialcompute::FinalizeRequest;
using ::fcp::confidentialcompute::FinalizeResponse;
using ::fcp::confidentialcompute::InitializeRequest;
using ::fcp::confidentialcompute::InitializeResponse;
using ::fcp::confidentialcompute::SessionRequest;
using ::fcp::confidentialcompute::SessionResponse;
using ::fcp::confidentialcompute::StreamInitializeRequest;
using ::fcp::confidentialcompute::WriteFinishedResponse;
using ::fcp::confidentialcompute::WriteRequest;
using ::oak::crypto::ClientEncryptor;
using ::oak::crypto::EncryptionKeyProvider;
using ::oak::crypto::v1::EncryptedRequest;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Gt;
using ::testing::IsEmpty;

constexpr int64_t kBytesPerKiB = 1024;

struct RecordingFnState {
  int init_calls = 0;
  int write_calls = 0;
  int commit_calls = 0;
  int finalize_calls = 0;
  std::string last_write_data;
};

struct RecordingFnBehavior {
  absl::Status finalize_status;
  bool emit_releasable_on_finalize;
};

// Direct Fn subclass (not inheriting from FirstRecordConfigDoFn or DoFn) used
// to verify MemoryTelemetryFn delegates all lifecycle methods and wraps any Fn.
class RecordingFn final : public Fn {
 public:
  RecordingFn(RecordingFnState* state, RecordingFnBehavior behavior)
      : state_(state), behavior_(std::move(behavior)) {}

  absl::Status InitializeReplica(google::protobuf::Any /*config*/, Context& /*context*/) override {
    ++state_->init_calls;
    return absl::OkStatus();
  }

  absl::StatusOr<WriteFinishedResponse> Write(WriteRequest /*write_request*/,
                                              std::string unencrypted_data,
                                              Context& /*context*/) override {
    ++state_->write_calls;
    state_->last_write_data = unencrypted_data;
    WriteFinishedResponse response;
    response.set_committed_size_bytes(static_cast<int64_t>(unencrypted_data.size()));
    return response;
  }

  absl::StatusOr<CommitResponse> Commit(CommitRequest /*commit_request*/,
                                        Context& /*context*/) override {
    ++state_->commit_calls;
    return CommitResponse();
  }

  absl::Status FinalizeReplica(google::protobuf::Any /*config*/, FnContext& context) override {
    ++state_->finalize_calls;
    if (behavior_.emit_releasable_on_finalize) {
      context.EmitReleasable(/*reencryption_key_index=*/0, Session::KV("released"),
                             /*src_state=*/std::nullopt, /*dst_state=*/"done");
    }
    return behavior_.finalize_status;
  }

 private:
  RecordingFnState* state_;
  RecordingFnBehavior behavior_;
};

class RecordingFnFactory final : public FnFactory {
 public:
  RecordingFnFactory(RecordingFnState* state, RecordingFnBehavior behavior)
      : state_(state), behavior_(std::move(behavior)) {}

  absl::StatusOr<std::unique_ptr<Fn>> CreateFn() const override {
    return std::make_unique<RecordingFn>(state_, behavior_);
  }

 private:
  RecordingFnState* state_;
  RecordingFnBehavior behavior_;
};

class FailingFnFactory final : public FnFactory {
 public:
  explicit FailingFnFactory(absl::Status status) : status_(std::move(status)) {}

  absl::StatusOr<std::unique_ptr<Fn>> CreateFn() const override { return status_; }

 private:
  absl::Status status_;
};

class NullReturningFnFactory final : public FnFactory {
 public:
  absl::StatusOr<std::unique_ptr<Fn>> CreateFn() const override { return nullptr; }
};

// In-process gRPC harness hosting a CreateFnWithMemoryTelemetry service.
class TransformTestHarness {
 public:
  explicit TransformTestHarness(FnFactoryProvider fn_factory_provider) {
    absl::StatusOr<EncryptionKeyProvider> key_provider = EncryptionKeyProvider::Create();
    CHECK_OK(key_provider);
    auto encryption_key_handle = std::make_unique<EncryptionKeyProvider>(std::move(*key_provider));
    absl::StatusOr<std::unique_ptr<ClientEncryptor>> encryptor =
        ClientEncryptor::Create(encryption_key_handle->GetSerializedPublicKey());
    CHECK_OK(encryptor);
    client_encryptor_ = std::move(*encryptor);

    service_ = CreateFnWithMemoryTelemetry(std::make_unique<testing::FakeSigningKey>(),
                                           std::move(fn_factory_provider),
                                           std::move(encryption_key_handle));

    int port = 0;
    grpc::ServerBuilder builder;
    builder.AddListeningPort("[::1]:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(service_.get());
    server_ = builder.BuildAndStart();
    CHECK(server_ != nullptr);
    stub_ = ConfidentialTransform::NewStub(
        grpc::CreateChannel(absl::StrCat("[::1]:", port), grpc::InsecureChannelCredentials()));
  }

  ~TransformTestHarness() { server_->Shutdown(); }

  grpc::Status Initialize() {
    AuthorizeConfidentialTransformResponse::AssociatedData associated_data;
    associated_data.add_authorized_logical_pipeline_policies_hashes("test_policy_hash");

    AuthorizeConfidentialTransformResponse::ProtectedResponse protected_response;
    protected_response.add_result_encryption_keys("test_result_key");

    absl::StatusOr<EncryptedRequest> encrypted = client_encryptor_->Encrypt(
        protected_response.SerializeAsString(), associated_data.SerializeAsString());
    CHECK_OK(encrypted);

    StreamInitializeRequest stream_request;
    InitializeRequest* init_request = stream_request.mutable_initialize_request();
    init_request->set_max_num_sessions(2);
    *init_request->mutable_protected_response() = std::move(*encrypted);

    grpc::ClientContext client_context;
    InitializeResponse init_response;
    std::unique_ptr<grpc::ClientWriter<StreamInitializeRequest>> writer =
        stub_->StreamInitialize(&client_context, &init_response);
    if (!writer->Write(stream_request)) {
      return grpc::Status(grpc::StatusCode::ABORTED, "Write to StreamInitialize failed.");
    }
    if (!writer->WritesDone()) {
      return grpc::Status(grpc::StatusCode::ABORTED, "WritesDone on StreamInitialize failed.");
    }
    return writer->Finish();
  }

  ConfidentialTransform::Stub* Stub() { return stub_.get(); }

 private:
  std::unique_ptr<ClientEncryptor> client_encryptor_;
  std::unique_ptr<FnConfidentialTransform> service_;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<ConfidentialTransform::Stub> stub_;
};

TEST(MemoryTelemetryTest, RecordMemoryMetricsFromContentsParsesValidVmHwm) {
  FakeContext context;
  FakeFnContext fn_context(context);
  const std::string status =
      "Name:\tmain\n"
      "VmHWM:\t  12345 kB\n"
      "VmRSS:\t   4096 kB\n";

  RecordMemoryMetricsFromContents(fn_context, status, std::nullopt);

  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)),
              Eq(12345 * kBytesPerKiB));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
}

TEST(MemoryTelemetryTest, ComputeBootMemoryBaselineComputesExpectedBytes) {
  const std::string meminfo =
      "MemTotal:        2048000 kB\n"
      "MemFree:          500000 kB\n"
      "MemAvailable:    1548000 kB\n";
  const std::string status =
      "VmHWM:\t  100000 kB\n"
      "VmRSS:\t   50000 kB\n";

  const std::optional<BootMemoryBaseline> baseline = ComputeBootMemoryBaseline(meminfo, status);

  ASSERT_TRUE(baseline.has_value());
  EXPECT_THAT(baseline->total_vm_memory_bytes, Eq(2048000 * kBytesPerKiB));
  // boot_used = (2048000 - 1548000) KiB = 500000 KiB; base_vm = 500000 - 50000 = 450000 KiB.
  EXPECT_THAT(baseline->base_vm_bytes, Eq(450000 * kBytesPerKiB));
}

TEST(MemoryTelemetryTest, ComputeBootMemoryBaselineClampsBaseVmBytesAtZero) {
  const std::string meminfo =
      "MemTotal:        1000000 kB\n"
      "MemAvailable:     950000 kB\n";
  const std::string status = "VmRSS:\t   80000 kB\n";

  const std::optional<BootMemoryBaseline> baseline = ComputeBootMemoryBaseline(meminfo, status);

  ASSERT_TRUE(baseline.has_value());
  EXPECT_THAT(baseline->total_vm_memory_bytes, Eq(1000000 * kBytesPerKiB));
  EXPECT_THAT(baseline->base_vm_bytes, Eq(0));

  const std::string available_exceeds_total =
      "MemTotal:        1000000 kB\n"
      "MemAvailable:    1200000 kB\n";
  const std::optional<BootMemoryBaseline> clamped_boot_used =
      ComputeBootMemoryBaseline(available_exceeds_total, status);

  ASSERT_TRUE(clamped_boot_used.has_value());
  EXPECT_THAT(clamped_boot_used->total_vm_memory_bytes, Eq(1000000 * kBytesPerKiB));
  EXPECT_THAT(clamped_boot_used->base_vm_bytes, Eq(0));
}

TEST(MemoryTelemetryTest, ComputeBootMemoryBaselineReturnsNulloptWhenFieldsMissingOrMalformed) {
  EXPECT_EQ(ComputeBootMemoryBaseline("MemTotal: 1000 kB\n", "VmRSS: 10 kB\n"), std::nullopt);
  EXPECT_EQ(ComputeBootMemoryBaseline("MemAvailable: 500 kB\n", "VmRSS: 10 kB\n"), std::nullopt);
  EXPECT_EQ(ComputeBootMemoryBaseline("MemTotal: 1000 kB\nMemAvailable: 500 kB\n", ""),
            std::nullopt);
  EXPECT_EQ(ComputeBootMemoryBaseline("MemTotal: 0 kB\nMemAvailable: 0 kB\n", "VmRSS: 0 kB\n"),
            std::nullopt);
}

TEST(MemoryTelemetryTest, RecordMemoryMetricsFromContentsEmitsAllCountersWithBaseline) {
  FakeContext context;
  FakeFnContext fn_context(context);
  const std::string status = "VmHWM:\t  120000 kB\n";
  const BootMemoryBaseline baseline{
      .total_vm_memory_bytes = 2048000 * kBytesPerKiB,
      .base_vm_bytes = 450000 * kBytesPerKiB,
  };

  RecordMemoryMetricsFromContents(fn_context, status, baseline);

  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)),
              Eq(120000 * kBytesPerKiB));
  EXPECT_THAT(context.GetCounters().at(std::string(kPeakVmMemoryBytes)),
              Eq((450000 + 120000) * kBytesPerKiB));
  EXPECT_THAT(context.GetCounters().at(std::string(kTotalVmMemoryBytes)),
              Eq(2048000 * kBytesPerKiB));
}

TEST(MemoryTelemetryTest, RecordMemoryMetricsFromContentsEmitsOnlyRssWithoutBaseline) {
  FakeContext context;
  FakeFnContext fn_context(context);
  const std::string status = "VmHWM:\t   64000 kB\n";

  RecordMemoryMetricsFromContents(fn_context, status, std::nullopt);

  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)),
              Eq(64000 * kBytesPerKiB));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
}

TEST(MemoryTelemetryTest, RecordMemoryMetricsFromContentsEmitsNothingWhenVmHwmInvalid) {
  FakeContext context;
  FakeFnContext fn_context(context);

  RecordMemoryMetricsFromContents(fn_context, "VmHWM:\t invalid kB\n", std::nullopt);

  EXPECT_THAT(context.GetCounters(), IsEmpty());
}

class RecordMemoryMetricsInvalidVmHwmTest : public ::testing::TestWithParam<std::string> {};

TEST_P(RecordMemoryMetricsInvalidVmHwmTest, EmitsNothing) {
  FakeContext context;
  FakeFnContext fn_context(context);

  RecordMemoryMetricsFromContents(fn_context, GetParam(), std::nullopt);

  EXPECT_THAT(context.GetCounters(), IsEmpty());
}

INSTANTIATE_TEST_SUITE_P(InvalidOrOverflowingVmHwmInputs, RecordMemoryMetricsInvalidVmHwmTest,
                         ::testing::Values("VmRSS:\t 1024 kB\n", "VmHWMTotal:\t 1024 kB\n",
                                           "VmHWM:\t 0 kB\n", "VmHWM:\t -5 kB\n",
                                           "VmHWM:\t 1024 MB\n", "VmHWM:\t abc kB\n",
                                           "VmHWM:\t 9007199254740992 kB\n"));

TEST(MemoryTelemetryTest, RecordMemoryMetricsFromContentsEmitsOnlyRssWhenPeakVmOverflows) {
  FakeContext context;
  FakeFnContext fn_context(context);
  const BootMemoryBaseline overflowing_baseline{
      .total_vm_memory_bytes = 2048000 * kBytesPerKiB,
      .base_vm_bytes = INT64_MAX - 100,
  };

  RecordMemoryMetricsFromContents(fn_context, "VmHWM:\t 1024 kB\n", overflowing_baseline);

  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)),
              Eq(1024 * kBytesPerKiB));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
}

TEST(MemoryTelemetryTest, RecordMemoryMetricsWithoutBaselineEmitsOnlyRss) {
  FakeContext context;
  FakeFnContext fn_context(context);

  RecordMemoryMetrics(fn_context, std::nullopt);

  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakContainerRssBytes)));
  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)), Gt(0));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
}

TEST(MemoryTelemetryTest, CaptureBootMemoryBaselineReturnsValidLiveBaseline) {
  const std::optional<BootMemoryBaseline> baseline = CaptureBootMemoryBaseline();

  ASSERT_TRUE(baseline.has_value());
  EXPECT_THAT(baseline->total_vm_memory_bytes, Gt(0));
  EXPECT_THAT(baseline->base_vm_bytes, Ge(0));

  FakeContext context;
  FakeFnContext fn_context(context);
  RecordMemoryMetrics(fn_context, baseline);

  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakContainerRssBytes)));
  ASSERT_TRUE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  const int64_t peak_rss = context.GetCounters().at(std::string(kPeakContainerRssBytes));
  EXPECT_THAT(peak_rss, Gt(0));
  EXPECT_THAT(context.GetCounters().at(std::string(kTotalVmMemoryBytes)),
              Eq(baseline->total_vm_memory_bytes));
  EXPECT_THAT(context.GetCounters().at(std::string(kPeakVmMemoryBytes)),
              Eq(baseline->base_vm_bytes + peak_rss));
}

TEST(MemoryTelemetryTest, MemoryTelemetryFnDelegatesLifecycleAndEmitsCountersWithBaseline) {
  RecordingFnState state;
  const BootMemoryBaseline baseline{
      .total_vm_memory_bytes = 2048000 * kBytesPerKiB,
      .base_vm_bytes = 450000 * kBytesPerKiB,
  };
  MemoryTelemetryFnFactory factory(
      std::make_unique<RecordingFnFactory>(
          &state, RecordingFnBehavior{.finalize_status = absl::OkStatus(),
                                      .emit_releasable_on_finalize = true}),
      baseline);

  absl::StatusOr<std::unique_ptr<Fn>> fn = factory.CreateFn();
  ASSERT_THAT(fn, IsOk());

  FakeContext context;
  ASSERT_THAT((*fn)->InitializeReplica(google::protobuf::Any(), context), IsOk());

  absl::StatusOr<WriteFinishedResponse> write_response =
      (*fn)->Write(WriteRequest(), "payload", context);
  ASSERT_THAT(write_response, IsOk());
  EXPECT_THAT(write_response->committed_size_bytes(), Eq(7));

  ASSERT_THAT((*fn)->Commit(CommitRequest(), context), IsOk());

  absl::StatusOr<FinalizeResponse> finalize_response =
      (*fn)->Finalize(FinalizeRequest(), BlobMetadata(), context);
  ASSERT_THAT(finalize_response, IsOk());
  EXPECT_THAT(finalize_response->release_token(), Eq("fake_release_token"));

  EXPECT_THAT(state.init_calls, Eq(1));
  EXPECT_THAT(state.write_calls, Eq(1));
  EXPECT_THAT(state.last_write_data, Eq("payload"));
  EXPECT_THAT(state.commit_calls, Eq(1));
  EXPECT_THAT(state.finalize_calls, Eq(1));

  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakContainerRssBytes)));
  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  ASSERT_TRUE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
  const int64_t peak_rss = context.GetCounters().at(std::string(kPeakContainerRssBytes));
  EXPECT_THAT(peak_rss, Gt(0));
  EXPECT_THAT(context.GetCounters().at(std::string(kPeakVmMemoryBytes)),
              Eq(baseline.base_vm_bytes + peak_rss));
  EXPECT_THAT(context.GetCounters().at(std::string(kTotalVmMemoryBytes)),
              Eq(baseline.total_vm_memory_bytes));
}

TEST(MemoryTelemetryTest, MemoryTelemetryFnEmitsOnlyRssWhenBaselineAbsent) {
  RecordingFnState state;
  MemoryTelemetryFn fn(std::make_unique<RecordingFn>(
                           &state, RecordingFnBehavior{.finalize_status = absl::OkStatus(),
                                                       .emit_releasable_on_finalize = false}),
                       std::nullopt);
  FakeContext context;
  FakeFnContext fn_context(context);

  ASSERT_THAT(fn.FinalizeReplica(google::protobuf::Any(), fn_context), IsOk());

  EXPECT_THAT(state.finalize_calls, Eq(1));
  ASSERT_TRUE(context.GetCounters().contains(std::string(kPeakContainerRssBytes)));
  EXPECT_THAT(context.GetCounters().at(std::string(kPeakContainerRssBytes)), Gt(0));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kPeakVmMemoryBytes)));
  EXPECT_FALSE(context.GetCounters().contains(std::string(kTotalVmMemoryBytes)));
}

TEST(MemoryTelemetryTest, MemoryTelemetryFnSkipsCountersWhenFinalizeReplicaFails) {
  RecordingFnState state;
  const BootMemoryBaseline baseline{
      .total_vm_memory_bytes = 2048000 * kBytesPerKiB,
      .base_vm_bytes = 450000 * kBytesPerKiB,
  };
  MemoryTelemetryFn fn(
      std::make_unique<RecordingFn>(
          &state, RecordingFnBehavior{.finalize_status = absl::AbortedError("aborted"),
                                      .emit_releasable_on_finalize = false}),
      baseline);
  FakeContext context;
  FakeFnContext fn_context(context);

  EXPECT_THAT(fn.FinalizeReplica(google::protobuf::Any(), fn_context),
              StatusIs(absl::StatusCode::kAborted));
  EXPECT_THAT(context.GetCounters(), IsEmpty());
}

TEST(MemoryTelemetryTest, MemoryTelemetryFnReturnsInternalErrorWhenInnerIsNull) {
  MemoryTelemetryFn fn(/*inner=*/nullptr, std::nullopt);
  FakeContext context;
  FakeFnContext fn_context(context);

  EXPECT_THAT(fn.InitializeReplica(google::protobuf::Any(), context),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(fn.Write(WriteRequest(), "data", context), StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(fn.Commit(CommitRequest(), context), StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(fn.FinalizeReplica(google::protobuf::Any(), fn_context),
              StatusIs(absl::StatusCode::kInternal));
  EXPECT_THAT(context.GetCounters(), IsEmpty());
}

TEST(MemoryTelemetryTest, MemoryTelemetryFnFactoryPropagatesErrorsAndRejectsNull) {
  MemoryTelemetryFnFactory null_inner(/*inner=*/nullptr, std::nullopt);
  EXPECT_THAT(null_inner.CreateFn(), StatusIs(absl::StatusCode::kInternal));

  MemoryTelemetryFnFactory failing(
      std::make_unique<FailingFnFactory>(absl::InvalidArgumentError("bad config")), std::nullopt);
  EXPECT_THAT(failing.CreateFn(), StatusIs(absl::StatusCode::kInvalidArgument));

  MemoryTelemetryFnFactory returns_null(std::make_unique<NullReturningFnFactory>(), std::nullopt);
  EXPECT_THAT(returns_null.CreateFn(), StatusIs(absl::StatusCode::kInternal));
}

TEST(MemoryTelemetryTest, CreateFnWithMemoryTelemetryEmitsAllCountersOverGrpc) {
  RecordingFnState state;
  TransformTestHarness harness([&state](const google::protobuf::Any& /*configuration*/,
                                        const google::protobuf::Any& /*config_constraints*/,
                                        const WriteConfigurationMap& /*write_configuration_map*/)
                                   -> absl::StatusOr<std::unique_ptr<FnFactory>> {
    return std::make_unique<RecordingFnFactory>(
        &state, RecordingFnBehavior{.finalize_status = absl::OkStatus(),
                                    .emit_releasable_on_finalize = false});
  });

  ASSERT_TRUE(harness.Initialize().ok());

  grpc::ClientContext session_context;
  std::unique_ptr<grpc::ClientReaderWriter<SessionRequest, SessionResponse>> stream =
      harness.Stub()->Session(&session_context);

  SessionRequest configure_request;
  configure_request.mutable_configure()->set_chunk_size(1000);
  ASSERT_TRUE(stream->Write(configure_request));
  SessionResponse configure_response;
  ASSERT_TRUE(stream->Read(&configure_response));
  EXPECT_TRUE(configure_response.has_configure());

  SessionRequest finalize_request;
  finalize_request.mutable_finalize();
  ASSERT_TRUE(stream->Write(finalize_request));
  SessionResponse finalize_response;
  ASSERT_TRUE(stream->Read(&finalize_response));
  ASSERT_TRUE(finalize_response.has_finalize());
  EXPECT_TRUE(stream->WritesDone());
  EXPECT_TRUE(stream->Finish().ok());

  const auto& counters = finalize_response.metrics().counters();
  ASSERT_TRUE(counters.contains(std::string(kPeakContainerRssBytes)));
  ASSERT_TRUE(counters.contains(std::string(kPeakVmMemoryBytes)));
  ASSERT_TRUE(counters.contains(std::string(kTotalVmMemoryBytes)));
  const int64_t peak_rss = counters.at(std::string(kPeakContainerRssBytes));
  EXPECT_THAT(peak_rss, Gt(0));
  EXPECT_THAT(counters.at(std::string(kTotalVmMemoryBytes)), Gt(0));
  EXPECT_THAT(counters.at(std::string(kPeakVmMemoryBytes)), Ge(peak_rss));
}

TEST(MemoryTelemetryTest, CreateFnWithMemoryTelemetrySkipsCountersOnFailedFinalizeOverGrpc) {
  RecordingFnState state;
  TransformTestHarness harness([&state](const google::protobuf::Any& /*configuration*/,
                                        const google::protobuf::Any& /*config_constraints*/,
                                        const WriteConfigurationMap& /*write_configuration_map*/)
                                   -> absl::StatusOr<std::unique_ptr<FnFactory>> {
    return std::make_unique<RecordingFnFactory>(
        &state, RecordingFnBehavior{.finalize_status = absl::AbortedError("aborted"),
                                    .emit_releasable_on_finalize = false});
  });

  ASSERT_TRUE(harness.Initialize().ok());

  grpc::ClientContext session_context;
  std::unique_ptr<grpc::ClientReaderWriter<SessionRequest, SessionResponse>> stream =
      harness.Stub()->Session(&session_context);

  SessionRequest configure_request;
  configure_request.mutable_configure()->set_chunk_size(1000);
  ASSERT_TRUE(stream->Write(configure_request));
  SessionResponse configure_response;
  ASSERT_TRUE(stream->Read(&configure_response));

  SessionRequest finalize_request;
  finalize_request.mutable_finalize();
  ASSERT_TRUE(stream->Write(finalize_request));
  SessionResponse finalize_response;
  EXPECT_FALSE(stream->Read(&finalize_response));
  EXPECT_THAT(stream->Finish().error_code(), Eq(grpc::StatusCode::ABORTED));
}

TEST(MemoryTelemetryTest, CreateFnWithMemoryTelemetryPropagatesProviderErrorsAndRejectsNull) {
  TransformTestHarness failing_harness([](const google::protobuf::Any& /*configuration*/,
                                          const google::protobuf::Any& /*config_constraints*/,
                                          const WriteConfigurationMap& /*write_configuration_map*/)
                                           -> absl::StatusOr<std::unique_ptr<FnFactory>> {
    return absl::InvalidArgumentError("invalid constraints");
  });
  EXPECT_THAT(failing_harness.Initialize().error_code(), Eq(grpc::StatusCode::INVALID_ARGUMENT));

  TransformTestHarness null_factory_harness(
      [](const google::protobuf::Any& /*configuration*/,
         const google::protobuf::Any& /*config_constraints*/,
         const WriteConfigurationMap& /*write_configuration_map*/)
          -> absl::StatusOr<std::unique_ptr<FnFactory>> { return nullptr; });
  EXPECT_THAT(null_factory_harness.Initialize().error_code(), Eq(grpc::StatusCode::INTERNAL));

  TransformTestHarness empty_provider_harness(FnFactoryProvider{});
  EXPECT_THAT(empty_provider_harness.Initialize().error_code(), Eq(grpc::StatusCode::INTERNAL));
}

}  // namespace
}  // namespace cobalt::trusted_shuffler
