#include <string.h>

#include "audio_crypto.h"

/* IDF v6（mbedTLS 4.x）：公共 mbedtls/aes.h 已移除，且芯片开了硬件 AES 加速时
 * esp_config.h 会关掉 MBEDTLS_AES_C，应用层只能走 PSA Crypto。
 * 这里用 PSA 的 AES-128-CBC（无填充）等价替换上游的 mbedtls_aes_crypt_cbc。 */
#include "psa/crypto.h"
#include "sodium.h"

/* AES-128-CBC 解密（无填充，输入长度必须为 16 的整数倍） */
static int aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv_in[16],
                              const uint8_t *input, uint8_t *output,
                              size_t len) {
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attr, 128);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&attr, PSA_ALG_CBC_NO_PADDING);

  if (psa_crypto_init() != PSA_SUCCESS) {
    return -1;
  }

  psa_key_id_t key_id = 0;
  if (psa_import_key(&attr, key, 16, &key_id) != PSA_SUCCESS) {
    return -1;
  }

  psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
  size_t olen = 0;
  size_t total = 0;
  psa_status_t st = psa_cipher_decrypt_setup(&op, key_id, PSA_ALG_CBC_NO_PADDING);
  if (st == PSA_SUCCESS) {
    st = psa_cipher_set_iv(&op, iv_in, 16);
  }
  if (st == PSA_SUCCESS) {
    st = psa_cipher_update(&op, input, len, output, len, &olen);
    total += olen;
  }
  if (st == PSA_SUCCESS) {
    st = psa_cipher_finish(&op, output + total, len - total, &olen);
    total += olen;
  }
  psa_cipher_abort(&op);
  psa_destroy_key(key_id);

  return (st == PSA_SUCCESS && total == len) ? 0 : -1;
}

int audio_crypto_decrypt_rtp(const audio_encrypt_t *encrypt,
                             const uint8_t *input, size_t input_len,
                             uint8_t *output, size_t output_capacity,
                             const uint8_t *full_packet,
                             size_t full_packet_len) {
  if (!encrypt || !input || !output) {
    return -1;
  }

  if (encrypt->type == AUDIO_ENCRYPT_NONE) {
    if (input_len > output_capacity) {
      return -1;
    }
    memcpy(output, input, input_len);
    return (int)input_len;
  }

  if (encrypt->type == AUDIO_ENCRYPT_AES_CBC) {
    if (input_len > output_capacity) {
      return -1;
    }

    uint8_t iv[16];
    memcpy(iv, encrypt->iv, sizeof(iv));

    size_t num_blocks = input_len / 16;
    size_t remainder = input_len % 16;
    size_t encrypted_len = num_blocks * 16;

    if (encrypted_len > 0) {
      if (aes128_cbc_decrypt(encrypt->key, iv, input, output,
                             encrypted_len) != 0) {
        return -1;
      }
    }

    if (remainder > 0) {
      memcpy(output + encrypted_len, input + encrypted_len, remainder);
    }

    return (int)input_len;
  }

  if (encrypt->type == AUDIO_ENCRYPT_CHACHA20_POLY1305) {
    // AirPlay 2 RTP: nonce = 4 zero bytes + last 8 bytes of packet,
    // AAD = RTP timestamp + SSRC (bytes 4-11 of the full packet).
    if (!full_packet || full_packet_len < 12) {
      return -1;
    }

    if (input_len < crypto_aead_chacha20poly1305_ietf_ABYTES + 8) {
      return -1;
    }

    uint8_t nonce[12] = {0};
    memcpy(nonce + 4, full_packet + full_packet_len - 8, 8);

    const uint8_t *aad = full_packet + 4;
    size_t aad_len = 8;

    size_t ciphertext_len = input_len - 8;

    unsigned long long decrypted_len = 0;
    int ret = crypto_aead_chacha20poly1305_ietf_decrypt(
        output, &decrypted_len, NULL, input, ciphertext_len, aad, aad_len,
        nonce, encrypt->key);
    if (ret != 0) {
      return -1;
    }

    return (int)decrypted_len;
  }

  return -1;
}

int audio_crypto_decrypt_buffered(const audio_encrypt_t *encrypt,
                                  const uint8_t *packet, size_t packet_len,
                                  uint8_t *output, size_t output_capacity) {
  if (!packet || !output) {
    return -1;
  }

  if (!encrypt || encrypt->type != AUDIO_ENCRYPT_CHACHA20_POLY1305) {
    if (packet_len <= 12) {
      return -1;
    }
    size_t payload_len = packet_len - 12;
    if (payload_len > output_capacity) {
      return -1;
    }
    memcpy(output, packet + 12, payload_len);
    return (int)payload_len;
  }

  if (packet_len < 36) {
    return -1;
  }

  // Buffered audio: AAD is bytes 4-11 (timestamp + SSRC), nonce in last 8
  // bytes.
  uint8_t nonce[12] = {0};
  memcpy(nonce + 4, packet + packet_len - 8, 8);

  const uint8_t *aad = packet + 4;
  size_t aad_len = 8;

  const uint8_t *ciphertext = packet + 12;
  size_t ciphertext_len = packet_len - 12 - 8;

  if (ciphertext_len >
      output_capacity + crypto_aead_chacha20poly1305_ietf_ABYTES) {
    return -1;
  }

  unsigned long long decrypted_len = 0;
  int ret = crypto_aead_chacha20poly1305_ietf_decrypt(
      output, &decrypted_len, NULL, ciphertext, ciphertext_len, aad, aad_len,
      nonce, encrypt->key);
  if (ret != 0) {
    return -1;
  }

  return (int)decrypted_len;
}
