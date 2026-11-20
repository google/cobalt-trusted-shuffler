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

#ifndef SRC_CONTAINERS_BASE_MEMORY_TELEMETRY_H_
#define SRC_CONTAINERS_BASE_MEMORY_TELEMETRY_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "cc/crypto/encryption_key.h"
#include "cc/crypto/signing_key.h"
#include "containers/fns/confidential_transform_server.h"
#include "containers/fns/fn.h"
#include "containers/fns/fn_factory.h"
#include "fcp/protos/confidentialcompute/confidential_transform.pb.h"
#include "google/protobuf/any.pb.h"

namespace cobalt::trusted_shuffler {

// Guest VM memory baseline captured once at container initialization before serving sessions.
struct BootMemoryBaseline {
  // Usable guest physical RAM reported by MemTotal in bytes.
  int64_t total_vm_memory_bytes = 0;

  // Non-container guest memory used at startup ((MemTotal - MemAvailable) - VmRSS) in bytes.
  int64_t base_vm_bytes = 0;
};

// Computes a BootMemoryBaseline from /proc/meminfo and /proc/self/status text snapshots.
// Returns std::nullopt if any required field is missing, malformed, out of range, or overflows.
std::optional<BootMemoryBaseline> ComputeBootMemoryBaseline(absl::string_view proc_meminfo_contents,
                                                            absl::string_view proc_status_contents);

// Reads /proc/meminfo and /proc/self/status to capture a startup guest memory baseline.
// Returns std::nullopt if /proc files cannot be read or parsed.
std::optional<BootMemoryBaseline> CaptureBootMemoryBaseline();

// Emits memory counters to context from /proc/self/status contents and an optional baseline.
// Always emits kPeakContainerRssBytes when VmHWM parses cleanly; also emits
// kPeakVmMemoryBytes and kTotalVmMemoryBytes when a valid baseline is supplied.
void RecordMemoryMetricsFromContents(confidential_federated_compute::fns::Fn::FnContext& context,
                                     absl::string_view proc_status_contents,
                                     std::optional<BootMemoryBaseline> baseline);

// Reads live /proc/self/status and emits memory counters using the supplied baseline.
// No-op if /proc/self/status cannot be read or parsed.
void RecordMemoryMetrics(confidential_federated_compute::fns::Fn::FnContext& context,
                         std::optional<BootMemoryBaseline> baseline);

// Decorator around any Fn that emits process and guest VM memory counters upon
// successful replica finalization.
class MemoryTelemetryFn final : public confidential_federated_compute::fns::Fn {
 public:
  MemoryTelemetryFn(std::unique_ptr<confidential_federated_compute::fns::Fn> inner,
                    std::optional<BootMemoryBaseline> baseline);
  ~MemoryTelemetryFn() override = default;

  absl::Status InitializeReplica(google::protobuf::Any config, Context& context) override;

  absl::StatusOr<fcp::confidentialcompute::WriteFinishedResponse> Write(
      fcp::confidentialcompute::WriteRequest write_request, std::string unencrypted_data,
      Context& context) override;

  absl::StatusOr<fcp::confidentialcompute::CommitResponse> Commit(
      fcp::confidentialcompute::CommitRequest commit_request, Context& context) override;

  absl::Status FinalizeReplica(google::protobuf::Any config, FnContext& context) override;

 private:
  std::unique_ptr<confidential_federated_compute::fns::Fn> inner_;
  std::optional<BootMemoryBaseline> baseline_;
};

// Decorator around any FnFactory that wraps created Fn sessions with
// MemoryTelemetryFn sharing an immutable BootMemoryBaseline owned by this factory.
class MemoryTelemetryFnFactory final : public confidential_federated_compute::fns::FnFactory {
 public:
  MemoryTelemetryFnFactory(std::unique_ptr<confidential_federated_compute::fns::FnFactory> inner,
                           std::optional<BootMemoryBaseline> baseline);
  ~MemoryTelemetryFnFactory() override = default;

  absl::StatusOr<std::unique_ptr<confidential_federated_compute::fns::Fn>> CreateFn()
      const override;

 private:
  std::unique_ptr<confidential_federated_compute::fns::FnFactory> inner_;
  std::optional<BootMemoryBaseline> baseline_;
};

// Creates a FnConfidentialTransform whose FnFactory is wrapped with
// MemoryTelemetryFnFactory using a BootMemoryBaseline captured once during
// StreamInitialize before any session is created.
std::unique_ptr<confidential_federated_compute::fns::FnConfidentialTransform>
CreateFnWithMemoryTelemetry(
    std::unique_ptr<oak::crypto::SigningKeyHandle> signing_key_handle,
    confidential_federated_compute::fns::FnFactoryProvider fn_factory_provider,
    std::unique_ptr<oak::crypto::EncryptionKeyHandle> encryption_key_handle);

}  // namespace cobalt::trusted_shuffler

#endif  // SRC_CONTAINERS_BASE_MEMORY_TELEMETRY_H_
