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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "cc/crypto/encryption_key.h"
#include "cc/crypto/signing_key.h"
#include "containers/fns/confidential_transform_server.h"
#include "containers/fns/fn.h"
#include "containers/fns/fn_factory.h"
#include "fcp/protos/confidentialcompute/confidential_transform.pb.h"
#include "google/protobuf/any.pb.h"
#include "src/containers/base/counter_names.h"

namespace cobalt::trusted_shuffler {
namespace {

using ::confidential_federated_compute::fns::Fn;
using ::confidential_federated_compute::fns::FnConfidentialTransform;
using ::confidential_federated_compute::fns::FnFactory;
using ::confidential_federated_compute::fns::FnFactoryProvider;
using ::confidential_federated_compute::fns::WriteConfigurationMap;

constexpr absl::string_view kProcMeminfoPath = "/proc/meminfo";
constexpr absl::string_view kProcSelfStatusPath = "/proc/self/status";
constexpr int64_t kBytesPerKiB = 1024;
constexpr int64_t kMaxKiB = std::numeric_limits<int64_t>::max() / kBytesPerKiB;

std::optional<std::string> ReadProcFile(const absl::string_view path) {
  std::ifstream stream((std::string(path)));
  if (!stream.is_open()) {
    return std::nullopt;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  if (stream.bad()) {
    return std::nullopt;
  }
  return buffer.str();
}

std::optional<int64_t> ParseProcMemoryBytes(const absl::string_view contents,
                                            const absl::string_view key_with_colon,
                                            const bool require_positive) {
  for (const absl::string_view raw_line : absl::StrSplit(contents, '\n')) {
    absl::string_view rest = absl::StripAsciiWhitespace(raw_line);
    if (!absl::ConsumePrefix(&rest, key_with_colon)) {
      continue;
    }
    rest = absl::StripLeadingAsciiWhitespace(rest);
    size_t digit_count = 0;
    while (digit_count < rest.size() &&
           absl::ascii_isdigit(static_cast<unsigned char>(rest[digit_count]))) {
      ++digit_count;
    }
    if (digit_count == 0) {
      return std::nullopt;
    }
    const absl::string_view unit = absl::StripAsciiWhitespace(rest.substr(digit_count));
    if (unit != "kB") {
      return std::nullopt;
    }
    int64_t value_kib = 0;
    if (!absl::SimpleAtoi(rest.substr(0, digit_count), &value_kib)) {
      return std::nullopt;
    }
    if (require_positive ? (value_kib <= 0) : (value_kib < 0)) {
      return std::nullopt;
    }
    if (value_kib > kMaxKiB) {
      return std::nullopt;
    }
    return value_kib * kBytesPerKiB;
  }
  return std::nullopt;
}

}  // namespace

std::optional<BootMemoryBaseline> ComputeBootMemoryBaseline(
    const absl::string_view proc_meminfo_contents, const absl::string_view proc_status_contents) {
  const std::optional<int64_t> mem_total_bytes =
      ParseProcMemoryBytes(proc_meminfo_contents, "MemTotal:", /*require_positive=*/true);
  const std::optional<int64_t> mem_available_bytes =
      ParseProcMemoryBytes(proc_meminfo_contents, "MemAvailable:", /*require_positive=*/false);
  const std::optional<int64_t> vm_rss_bytes =
      ParseProcMemoryBytes(proc_status_contents, "VmRSS:", /*require_positive=*/false);
  if (!mem_total_bytes.has_value() || !mem_available_bytes.has_value() ||
      !vm_rss_bytes.has_value()) {
    return std::nullopt;
  }
  const int64_t boot_used_bytes = std::max<int64_t>(0, *mem_total_bytes - *mem_available_bytes);
  const int64_t base_vm_bytes = std::max<int64_t>(0, boot_used_bytes - *vm_rss_bytes);
  return BootMemoryBaseline{
      .total_vm_memory_bytes = *mem_total_bytes,
      .base_vm_bytes = base_vm_bytes,
  };
}

std::optional<BootMemoryBaseline> CaptureBootMemoryBaseline() {
  const std::optional<std::string> proc_meminfo = ReadProcFile(kProcMeminfoPath);
  const std::optional<std::string> proc_status = ReadProcFile(kProcSelfStatusPath);
  if (!proc_meminfo.has_value() || !proc_status.has_value()) {
    return std::nullopt;
  }
  return ComputeBootMemoryBaseline(*proc_meminfo, *proc_status);
}

void RecordMemoryMetricsFromContents(Fn::FnContext& context,
                                     const absl::string_view proc_status_contents,
                                     const std::optional<BootMemoryBaseline> baseline) {
  const std::optional<int64_t> peak_rss_bytes =
      ParseProcMemoryBytes(proc_status_contents, "VmHWM:", /*require_positive=*/true);
  if (!peak_rss_bytes.has_value()) {
    return;
  }
  context.IncrementCounterBy(kPeakContainerRssBytes, *peak_rss_bytes);
  if (!baseline.has_value() || baseline->total_vm_memory_bytes <= 0 ||
      baseline->base_vm_bytes < 0) {
    return;
  }
  if (*peak_rss_bytes > std::numeric_limits<int64_t>::max() - baseline->base_vm_bytes) {
    return;
  }
  context.IncrementCounterBy(kPeakVmMemoryBytes, baseline->base_vm_bytes + *peak_rss_bytes);
  context.IncrementCounterBy(kTotalVmMemoryBytes, baseline->total_vm_memory_bytes);
}

void RecordMemoryMetrics(Fn::FnContext& context, const std::optional<BootMemoryBaseline> baseline) {
  const std::optional<std::string> proc_status = ReadProcFile(kProcSelfStatusPath);
  if (!proc_status.has_value()) {
    return;
  }
  RecordMemoryMetricsFromContents(context, *proc_status, baseline);
}

MemoryTelemetryFn::MemoryTelemetryFn(std::unique_ptr<Fn> inner,
                                     const std::optional<BootMemoryBaseline> baseline)
    : inner_(std::move(inner)), baseline_(baseline) {}

absl::Status MemoryTelemetryFn::InitializeReplica(google::protobuf::Any config, Context& context) {
  if (inner_ == nullptr) {
    return absl::InternalError("Inner Fn is null.");
  }
  return inner_->InitializeReplica(std::move(config), context);
}

absl::StatusOr<fcp::confidentialcompute::WriteFinishedResponse> MemoryTelemetryFn::Write(
    fcp::confidentialcompute::WriteRequest write_request, std::string unencrypted_data,
    Context& context) {
  if (inner_ == nullptr) {
    return absl::InternalError("Inner Fn is null.");
  }
  return inner_->Write(std::move(write_request), std::move(unencrypted_data), context);
}

absl::StatusOr<fcp::confidentialcompute::CommitResponse> MemoryTelemetryFn::Commit(
    fcp::confidentialcompute::CommitRequest commit_request, Context& context) {
  if (inner_ == nullptr) {
    return absl::InternalError("Inner Fn is null.");
  }
  return inner_->Commit(std::move(commit_request), context);
}

absl::Status MemoryTelemetryFn::FinalizeReplica(google::protobuf::Any config, FnContext& context) {
  if (inner_ == nullptr) {
    return absl::InternalError("Inner Fn is null.");
  }
  absl::Status status = inner_->FinalizeReplica(std::move(config), context);
  if (status.ok()) {
    RecordMemoryMetrics(context, baseline_);
  }
  return status;
}

MemoryTelemetryFnFactory::MemoryTelemetryFnFactory(std::unique_ptr<FnFactory> inner,
                                                   const std::optional<BootMemoryBaseline> baseline)
    : inner_(std::move(inner)), baseline_(baseline) {}

absl::StatusOr<std::unique_ptr<Fn>> MemoryTelemetryFnFactory::CreateFn() const {
  if (inner_ == nullptr) {
    return absl::InternalError("Inner FnFactory is null.");
  }
  absl::StatusOr<std::unique_ptr<Fn>> inner_fn = inner_->CreateFn();
  if (!inner_fn.ok()) {
    return inner_fn.status();
  }
  if (*inner_fn == nullptr) {
    return absl::InternalError("Inner FnFactory returned null Fn.");
  }
  return std::make_unique<MemoryTelemetryFn>(std::move(*inner_fn), baseline_);
}

std::unique_ptr<FnConfidentialTransform> CreateFnWithMemoryTelemetry(
    std::unique_ptr<oak::crypto::SigningKeyHandle> signing_key_handle,
    FnFactoryProvider fn_factory_provider,
    std::unique_ptr<oak::crypto::EncryptionKeyHandle> encryption_key_handle) {
  return std::make_unique<FnConfidentialTransform>(
      std::move(signing_key_handle),
      [fn_factory_provider = std::move(fn_factory_provider)](
          const google::protobuf::Any& configuration,
          const google::protobuf::Any& config_constraints,
          const WriteConfigurationMap& write_configuration_map) mutable
          -> absl::StatusOr<std::unique_ptr<FnFactory>> {
        if (!fn_factory_provider) {
          return absl::InternalError("FnFactoryProvider is null.");
        }
        absl::StatusOr<std::unique_ptr<FnFactory>> inner_factory =
            fn_factory_provider(configuration, config_constraints, write_configuration_map);
        if (!inner_factory.ok()) {
          return inner_factory.status();
        }
        if (*inner_factory == nullptr) {
          return absl::InternalError("FnFactoryProvider returned null FnFactory.");
        }
        return std::make_unique<MemoryTelemetryFnFactory>(std::move(*inner_factory),
                                                          CaptureBootMemoryBaseline());
      },
      std::move(encryption_key_handle));
}

}  // namespace cobalt::trusted_shuffler
