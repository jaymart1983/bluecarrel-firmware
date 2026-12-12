#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

/**
 * Per-device NIST P-256 keypair for BCE1 (Bluecarrel Encrypted Books).
 *
 * The 32-byte private scalar is generated once and persisted in ESP32 NVS
 * (Preferences namespace "bcekey", key "priv") so it never touches the SD card.
 * The uncompressed 65-byte public key (0x04 || X || Y) is derived in RAM on boot
 * and advertised to paired companion apps via the BLE `about` document.
 */
class BceKeyStore {
 public:
  static constexpr size_t PRIV_KEY_BYTES = 32;
  static constexpr size_t PUB_KEY_BYTES = 65;
  static constexpr size_t PUB_KEY_HEX_CHARS = PUB_KEY_BYTES * 2;
  static constexpr size_t SHARED_SECRET_BYTES = 32;

  static BceKeyStore& getInstance();

  // Loads an existing keypair from NVS without generating one if absent.
  // Used early in boot before the radio is up so sleep-resume can open BCE books
  // immediately while first-time key generation waits for the hardware TRNG.
  bool loadExisting();

  // Loads the device keypair from NVS, or generates and persists a fresh P-256
  // keypair if none exists yet. Idempotent once ready.
  bool load();

  bool isReady() const { return ready_; }

  // 65-byte uncompressed P-256 public key (0x04 || X(32) || Y(32)).
  const uint8_t* publicKeyBytes() const { return pubKey_.data(); }

  // 130-character lowercase hex encoding of publicKeyBytes(), or "" if not ready.
  const char* publicKeyHex() const { return pubKeyHex_; }

  // Computes the 32-byte big-endian ECDH shared X coordinate with a peer's
  // 65-byte uncompressed P-256 public key.
  bool computeSharedSecret(const uint8_t peerPubKey[PUB_KEY_BYTES], uint8_t outSharedX[SHARED_SECRET_BYTES]) const;

 private:
  BceKeyStore() = default;

  bool deriveAndCachePublicKey();
  void formatPublicKeyHex();

  std::array<uint8_t, PRIV_KEY_BYTES> privKey_{};
  std::array<uint8_t, PUB_KEY_BYTES> pubKey_{};
  char pubKeyHex_[PUB_KEY_HEX_CHARS + 1] = {};
  bool ready_ = false;
};

#define BCE_KEYS BceKeyStore::getInstance()
