#include "BceKeyStore.h"

#include <Logging.h>
#include <Memory.h>
#include <Preferences.h>
#include <esp_random.h>
#include <mbedtls/bignum.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecp.h>
#include <mbedtls/platform_util.h>

#include <cstring>

namespace {

constexpr const char* TAG = "BCEKEY";
constexpr const char* NVS_NAMESPACE = "bcekey";
constexpr const char* KEY_PRIV = "priv";
constexpr char HEX_DIGITS[] = "0123456789abcdef";

int espRngCallback(void*, unsigned char* output, const size_t len) {
  esp_fill_random(output, len);
  return 0;
}

// Heap-allocated mbedtls ECP working set to keep task stack usage well under 256 bytes.
struct EcpWork {
  mbedtls_ecp_group grp;
  mbedtls_mpi d;
  mbedtls_mpi z;
  mbedtls_ecp_point q;

  EcpWork() {
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&q);
  }
  ~EcpWork() {
    mbedtls_ecp_point_free(&q);
    mbedtls_mpi_free(&z);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
  }
  EcpWork(const EcpWork&) = delete;
  EcpWork& operator=(const EcpWork&) = delete;
};

}  // namespace

BceKeyStore& BceKeyStore::getInstance() {
  static BceKeyStore instance;
  return instance;
}

void BceKeyStore::formatPublicKeyHex() {
  for (size_t i = 0; i < PUB_KEY_BYTES; i++) {
    pubKeyHex_[i * 2] = HEX_DIGITS[(pubKey_[i] >> 4) & 0x0F];
    pubKeyHex_[i * 2 + 1] = HEX_DIGITS[pubKey_[i] & 0x0F];
  }
  pubKeyHex_[PUB_KEY_HEX_CHARS] = '\0';
}

bool BceKeyStore::deriveAndCachePublicKey() {
  auto work = makeUniqueNoThrow<EcpWork>();
  if (!work) {
    LOG_ERR(TAG, "OOM: EcpWork");
    return false;
  }

  int ret = mbedtls_ecp_group_load(&work->grp, MBEDTLS_ECP_DP_SECP256R1);
  if (ret != 0) {
    LOG_ERR(TAG, "ecp_group_load failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_mpi_read_binary(&work->d, privKey_.data(), privKey_.size());
  if (ret != 0 || mbedtls_ecp_check_privkey(&work->grp, &work->d) != 0) {
    LOG_ERR(TAG, "Stored P-256 private scalar is invalid");
    return false;
  }

  ret = mbedtls_ecp_mul(&work->grp, &work->q, &work->d, &work->grp.G, espRngCallback, nullptr);
  if (ret != 0) {
    LOG_ERR(TAG, "ecp_mul failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  size_t olen = 0;
  ret = mbedtls_ecp_point_write_binary(&work->grp, &work->q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pubKey_.data(),
                                       pubKey_.size());
  if (ret != 0 || olen != PUB_KEY_BYTES || pubKey_[0] != 0x04) {
    LOG_ERR(TAG, "ecp_point_write_binary failed: -0x%04X (len=%u)", static_cast<unsigned>(-ret),
            static_cast<unsigned>(olen));
    return false;
  }

  formatPublicKeyHex();
  ready_ = true;
  return true;
}

bool BceKeyStore::loadExisting() {
  if (ready_) return true;

  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, true)) {
    return false;
  }

  const bool havePriv = prefs.isKey(KEY_PRIV) && prefs.getBytesLength(KEY_PRIV) == PRIV_KEY_BYTES &&
                        prefs.getBytes(KEY_PRIV, privKey_.data(), privKey_.size()) == PRIV_KEY_BYTES;
  prefs.end();

  if (!havePriv) {
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    return false;
  }

  if (!deriveAndCachePublicKey()) {
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    pubKey_.fill(0);
    pubKeyHex_[0] = '\0';
    ready_ = false;
    return false;
  }

  LOG_INF(TAG, "Loaded device BCE1 P-256 keypair");
  return true;
}

bool BceKeyStore::load() {
  if (ready_) return true;
  if (loadExisting()) return true;

  auto work = makeUniqueNoThrow<EcpWork>();
  if (!work) {
    LOG_ERR(TAG, "OOM: EcpWork");
    return false;
  }

  int ret = mbedtls_ecp_group_load(&work->grp, MBEDTLS_ECP_DP_SECP256R1);
  if (ret != 0) {
    LOG_ERR(TAG, "ecp_group_load failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_ecp_gen_keypair(&work->grp, &work->d, &work->q, espRngCallback, nullptr);
  if (ret != 0) {
    LOG_ERR(TAG, "ecp_gen_keypair failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_mpi_write_binary(&work->d, privKey_.data(), privKey_.size());
  if (ret != 0) {
    LOG_ERR(TAG, "mpi_write_binary failed: -0x%04X", static_cast<unsigned>(-ret));
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    return false;
  }

  size_t olen = 0;
  ret = mbedtls_ecp_point_write_binary(&work->grp, &work->q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pubKey_.data(),
                                       pubKey_.size());
  if (ret != 0 || olen != PUB_KEY_BYTES || pubKey_[0] != 0x04) {
    LOG_ERR(TAG, "ecp_point_write_binary failed: -0x%04X", static_cast<unsigned>(-ret));
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    pubKey_.fill(0);
    return false;
  }

  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) {
    LOG_ERR(TAG, "Could not open NVS namespace %s", NVS_NAMESPACE);
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    pubKey_.fill(0);
    return false;
  }

  const size_t written = prefs.putBytes(KEY_PRIV, privKey_.data(), privKey_.size());
  prefs.end();
  if (written != PRIV_KEY_BYTES) {
    LOG_ERR(TAG, "Could not persist P-256 private scalar to NVS");
    mbedtls_platform_zeroize(privKey_.data(), privKey_.size());
    pubKey_.fill(0);
    return false;
  }

  formatPublicKeyHex();
  ready_ = true;
  LOG_INF(TAG, "Generated and persisted new device BCE1 P-256 keypair");
  return true;
}

bool BceKeyStore::computeSharedSecret(const uint8_t peerPubKey[PUB_KEY_BYTES],
                                      uint8_t outSharedX[SHARED_SECRET_BYTES]) const {
  if (!ready_ || !peerPubKey || !outSharedX || peerPubKey[0] != 0x04) {
    LOG_ERR(TAG, "Invalid arguments or key store not ready");
    return false;
  }

  auto work = makeUniqueNoThrow<EcpWork>();
  if (!work) {
    LOG_ERR(TAG, "OOM: EcpWork");
    return false;
  }

  int ret = mbedtls_ecp_group_load(&work->grp, MBEDTLS_ECP_DP_SECP256R1);
  if (ret != 0) {
    LOG_ERR(TAG, "ecp_group_load failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_ecp_point_read_binary(&work->grp, &work->q, peerPubKey, PUB_KEY_BYTES);
  if (ret != 0 || mbedtls_ecp_check_pubkey(&work->grp, &work->q) != 0) {
    LOG_ERR(TAG, "Invalid peer P-256 public key");
    return false;
  }

  ret = mbedtls_mpi_read_binary(&work->d, privKey_.data(), privKey_.size());
  if (ret != 0) {
    LOG_ERR(TAG, "mpi_read_binary failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_ecdh_compute_shared(&work->grp, &work->z, &work->q, &work->d, espRngCallback, nullptr);
  if (ret != 0) {
    LOG_ERR(TAG, "ecdh_compute_shared failed: -0x%04X", static_cast<unsigned>(-ret));
    return false;
  }

  ret = mbedtls_mpi_write_binary(&work->z, outSharedX, SHARED_SECRET_BYTES);
  if (ret != 0) {
    LOG_ERR(TAG, "mpi_write_binary(shared) failed: -0x%04X", static_cast<unsigned>(-ret));
    mbedtls_platform_zeroize(outSharedX, SHARED_SECRET_BYTES);
    return false;
  }

  return true;
}
