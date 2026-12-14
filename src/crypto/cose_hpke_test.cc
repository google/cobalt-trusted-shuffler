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

#include <string>
#include <utility>

#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "containers/crypto.h"
#include "containers/crypto_test_utils.h"
#include "fcp/confidentialcompute/crypto.h"
#include "fcp/protos/confidentialcompute/confidential_transform.pb.h"
#include "gmock/gmock.h"
#include "google/protobuf/any.pb.h"
#include "gtest/gtest.h"

namespace cobalt::trusted_shuffler {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::confidential_federated_compute::Decryptor;
using ::confidential_federated_compute::crypto_test_utils::GenerateKeyPair;
using ::fcp::confidential_compute::EncryptMessageResult;
using ::fcp::confidential_compute::MessageEncryptor;
using ::fcp::confidentialcompute::BlobMetadata;

// Guards the `.bazelrc` `support_cbor=true` opt-in. Without it, upstream
// federated-compute compiles COSE/CBOR stubs that return UNIMPLEMENTED for key
// encoding and decoding while container tests pass with fake session contexts.
TEST(CoseHpkeTest, EncryptsAndDecryptsBlobWithCoseKeys) {
  constexpr absl::string_view kKeyId = "test-key-id";
  constexpr absl::string_view kPlaintext = "cose-hpke-round-trip-payload";
  constexpr absl::string_view kAssociatedData = "test-associated-data";

  const auto [public_key, private_key] = GenerateKeyPair(std::string(kKeyId));

  const MessageEncryptor encryptor;
  const absl::StatusOr<EncryptMessageResult> encrypted =
      encryptor.Encrypt(kPlaintext, public_key, kAssociatedData);
  ASSERT_THAT(encrypted, IsOk());

  BlobMetadata metadata;
  metadata.set_compression_type(BlobMetadata::COMPRESSION_TYPE_NONE);
  metadata.set_total_size_bytes(encrypted->ciphertext.size());
  BlobMetadata::HpkePlusAeadMetadata* const hpke_metadata = metadata.mutable_hpke_plus_aead_data();
  hpke_metadata->set_ciphertext_associated_data(kAssociatedData);
  hpke_metadata->set_encrypted_symmetric_key(encrypted->encrypted_symmetric_key);
  hpke_metadata->set_encapsulated_public_key(encrypted->encapped_key);
  google::protobuf::Any associated_metadata;
  associated_metadata.set_type_url("type.googleapis.com/test.Metadata");
  associated_metadata.set_value(kAssociatedData);
  *hpke_metadata->mutable_kms_symmetric_key_associated_data()->mutable_associated_metadata() =
      std::move(associated_metadata);

  Decryptor decryptor({private_key});
  EXPECT_THAT(decryptor.DecryptBlob(metadata, encrypted->ciphertext, kKeyId),
              IsOkAndHolds(kPlaintext));
}

}  // namespace
}  // namespace cobalt::trusted_shuffler
