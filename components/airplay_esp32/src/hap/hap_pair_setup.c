#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "hap.h"
#include "hap_internal.h"
#include "srp.h"
#include "tlv8.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "sodium.h"

static const char *TAG = "hap_setup";

#define TLV_TYPE_METHOD 0x00
#define TLV_TYPE_SALT   0x02
#define TLV_TYPE_PROOF  0x04
#define TLV_TYPE_FLAGS  0x13

#define PAIR_SETUP_M1 1
#define PAIR_SETUP_M2 2
#define PAIR_SETUP_M3 3
#define PAIR_SETUP_M4 4
#define PAIR_SETUP_M5 5
#define PAIR_SETUP_M6 6

esp_err_t hap_pair_setup_m1(hap_session_t *session, const uint8_t *input,
                            size_t input_len, uint8_t *output,
                            size_t output_capacity, size_t *output_len) {
  size_t state_len = 0;
  size_t flags_len = 0;
  const uint8_t *state =
      tlv8_find(input, input_len, TLV_TYPE_STATE, &state_len);
  const uint8_t *flags =
      tlv8_find(input, input_len, TLV_TYPE_FLAGS, &flags_len);

  if (!state || state_len != 1 || state[0] != PAIR_SETUP_M1) {
    ESP_LOGE(TAG, "Invalid pair-setup M1 state");
    return ESP_ERR_INVALID_ARG;
  }

  bool transient = false;
  if (flags && flags_len == 1) {
    transient = (flags[0] & 0x10) != 0;
  }
  session->pair_setup_transient = transient;

  if (session->srp) {
    srp_session_free(session->srp);
  }
  session->srp = srp_session_create();
  if (!session->srp) {
    ESP_LOGE(TAG, "Failed to create SRP session");
    return ESP_ERR_NO_MEM;
  }

  /* HAP pair-setup 的 SRP 密码就是配网 PIN。README/机身约定是 3939；
   * transient（AirPlay）与 Home App 的普通添加必须用同一个 PIN，
   * 否则 B（用 v 算）与 verify 阶段的 S/M1 会不一致，客户端必拒 M4。 */
  const char *password = "3939";
  ESP_LOGI(TAG, "M1: flags=0x%02x transient=%d, SRP user='Pair-Setup' pin='%s'",
           (flags && flags_len == 1) ? flags[0] : 0, (int)transient, password);
  esp_err_t err = srp_start(session->srp, "Pair-Setup", password);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start SRP: %d", err);
    return err;
  }

  size_t pk_len = 0;
  const uint8_t *salt = srp_get_salt(session->srp);
  const uint8_t *pk = srp_get_public_key(session->srp, &pk_len);

  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_SETUP_M2);
  tlv8_encode(&enc, TLV_TYPE_SALT, salt, SRP_SALT_BYTES);
  tlv8_encode(&enc, TLV_TYPE_PUBLIC_KEY, pk, pk_len);

  *output_len = tlv8_encoder_size(&enc);
  session->pair_setup_state = PAIR_SETUP_M2;
  return ESP_OK;
}

esp_err_t hap_pair_setup_m3(hap_session_t *session, const uint8_t *input,
                            size_t input_len, uint8_t *output,
                            size_t output_capacity, size_t *output_len) {
  if (!session->srp) {
    ESP_LOGE(TAG, "No SRP session for M3");
    return ESP_ERR_INVALID_STATE;
  }

  size_t state_len = 0;
  size_t pk_len = 0;
  size_t proof_len = 0;
  const uint8_t *state =
      tlv8_find(input, input_len, TLV_TYPE_STATE, &state_len);

  if (!state || state_len != 1 || state[0] != PAIR_SETUP_M3) {
    ESP_LOGE(TAG, "Invalid pair-setup M3 state");
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t client_pk[512];
  if (!tlv8_decode_concat(input, input_len, TLV_TYPE_PUBLIC_KEY, client_pk,
                          sizeof(client_pk), &pk_len)) {
    ESP_LOGE(TAG, "Missing client public key in M3");
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t client_proof[64];
  if (!tlv8_decode_concat(input, input_len, TLV_TYPE_PROOF, client_proof,
                          sizeof(client_proof), &proof_len)) {
    ESP_LOGE(TAG, "Missing client proof in M3");
    return ESP_ERR_INVALID_ARG;
  }

  ESP_LOGI(TAG, "M3: client A=%u B, proof=%u B", (unsigned)pk_len,
           (unsigned)proof_len);

  esp_err_t err = srp_verify_client(session->srp, client_pk, pk_len,
                                    client_proof, proof_len);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "M4: sending TLV error 0x02 (SRP verification failed)");
    tlv8_encoder_t enc;
    tlv8_encoder_init(&enc, output, output_capacity);
    tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_SETUP_M4);
    tlv8_encode_byte(&enc, TLV_TYPE_ERROR, 0x02);
    *output_len = tlv8_encoder_size(&enc);
    return ESP_OK;
  }

  if (session->pair_setup_transient) {
    size_t srp_key_len = 0;
    const uint8_t *srp_key = srp_get_session_key(session->srp, &srp_key_len);
    if (!srp_key || srp_key_len == 0) {
      ESP_LOGE(TAG, "Missing SRP session key for transient pairing");
      return ESP_ERR_INVALID_STATE;
    }

    memcpy(session->shared_secret, srp_key, 32);
    hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, srp_key, srp_key_len,
                    (uint8_t *)"Control-Read-Encryption-Key", 27,
                    session->encrypt_key, 32);
    hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, srp_key, srp_key_len,
                    (uint8_t *)"Control-Write-Encryption-Key", 28,
                    session->decrypt_key, 32);
    session->encrypt_nonce = 0;
    session->decrypt_nonce = 0;
    session->session_established = true;
  }

  const uint8_t *server_proof = srp_get_proof(session->srp);

  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_SETUP_M4);
  tlv8_encode(&enc, TLV_TYPE_PROOF, server_proof, SRP_PROOF_BYTES);

  *output_len = tlv8_encoder_size(&enc);
  session->pair_setup_state = PAIR_SETUP_M4;
  ESP_LOGI(TAG, "M4: server proof sent (%u B)", (unsigned)*output_len);

  return ESP_OK;
}

static void pair_setup_send_error(uint8_t *output, size_t output_capacity,
                                  size_t *output_len, uint8_t state,
                                  uint8_t error) {
  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  tlv8_encode_byte(&enc, TLV_TYPE_STATE, state);
  tlv8_encode_byte(&enc, TLV_TYPE_ERROR, error);
  *output_len = tlv8_encoder_size(&enc);
}

esp_err_t hap_pair_setup_m5(hap_session_t *session, const uint8_t *input,
                            size_t input_len, uint8_t *output,
                            size_t output_capacity, size_t *output_len) {
  if (!session->srp) {
    ESP_LOGE(TAG, "No SRP session for M5");
    return ESP_ERR_INVALID_STATE;
  }

  size_t state_len = 0;
  const uint8_t *state =
      tlv8_find(input, input_len, TLV_TYPE_STATE, &state_len);

  if (!state || state_len != 1 || state[0] != PAIR_SETUP_M5) {
    ESP_LOGE(TAG, "Invalid pair-setup M5 state");
    return ESP_ERR_INVALID_ARG;
  }

  /* M5 的 512B 缓冲 + libsodium 的 Ed25519 验签栈（约 1.5KB）叠加会超过
   * RTSP client 的 6KB 栈（实测 LoadProhibited）。大缓冲统一放堆上。 */
  uint8_t *work = malloc(2048);
  if (!work) {
    return ESP_ERR_NO_MEM;
  }
  uint8_t *encrypted = work;              /* 512 */
  uint8_t *decrypted = work + 512;        /* 512 */
  uint8_t *controller_info = work + 1024; /* 192 */
  uint8_t *accessory_info = work + 1216;  /* 96 */
  uint8_t *sub_tlv = work + 1312;         /* 256 */
  uint8_t *encrypted_out = work + 1568;   /* 304 */

  size_t encrypted_len = 0;
  if (!tlv8_decode_concat(input, input_len, TLV_TYPE_ENCRYPTED_DATA, encrypted,
                          512, &encrypted_len)) {
    ESP_LOGE(TAG, "Missing encrypted data in M5");
    free(work);
    return ESP_ERR_INVALID_ARG;
  }

  size_t srp_key_len = 0;
  const uint8_t *srp_key = srp_get_session_key(session->srp, &srp_key_len);
  if (!srp_key || srp_key_len == 0) {
    ESP_LOGE(TAG, "Missing SRP session key");
    free(work);
    return ESP_ERR_INVALID_STATE;
  }

  uint8_t setup_key[32];
  hap_hkdf_sha512((uint8_t *)"Pair-Setup-Encrypt-Salt", 23, srp_key,
                  srp_key_len, (uint8_t *)"Pair-Setup-Encrypt-Info", 23,
                  setup_key, 32);

  uint8_t nonce5[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '5'};
  unsigned long long decrypted_len = 0;

  if (crypto_aead_chacha20poly1305_ietf_decrypt(
          decrypted, &decrypted_len, NULL, encrypted, encrypted_len, NULL, 0,
          nonce5, setup_key) != 0) {
    ESP_LOGE(TAG, "M5 decryption failed");
    pair_setup_send_error(output, output_capacity, output_len, PAIR_SETUP_M6,
                          TLV_ERROR_AUTHENTICATION);
    goto done;
  }
  ESP_LOGI(TAG, "M5 decrypted %u B", (unsigned)decrypted_len);
  /* M5 子 TLV：iOS 的 pairing id + Ed25519 LTPK + 对
   * (ControllerX || id || LTPK) 的签名。 */
  uint8_t controller_id[128];
  size_t controller_id_len = 0;
  uint8_t controller_ltpk[32];
  size_t controller_ltpk_len = 0;
  uint8_t controller_sig[64];
  size_t controller_sig_len = 0;

  if (!tlv8_decode_concat(decrypted, (size_t)decrypted_len, TLV_TYPE_IDENTIFIER,
                          controller_id, sizeof(controller_id),
                          &controller_id_len) ||
      !tlv8_decode_concat(decrypted, (size_t)decrypted_len, TLV_TYPE_PUBLIC_KEY,
                          controller_ltpk, sizeof(controller_ltpk),
                          &controller_ltpk_len) ||
      !tlv8_decode_concat(decrypted, (size_t)decrypted_len, TLV_TYPE_SIGNATURE,
                          controller_sig, sizeof(controller_sig),
                          &controller_sig_len) ||
      controller_id_len == 0 || controller_ltpk_len != 32 ||
      controller_sig_len != 64) {
    ESP_LOGE(TAG, "M5 sub-TLV incomplete (id=%u pk=%u sig=%u)",
             (unsigned)controller_id_len, (unsigned)controller_ltpk_len,
             (unsigned)controller_sig_len);
    pair_setup_send_error(output, output_capacity, output_len, PAIR_SETUP_M6,
                          TLV_ERROR_AUTHENTICATION);
    goto done;
  }
  ESP_LOGI(TAG, "M5 sub-TLV: id=%u B pk=%u B sig=%u B",
           (unsigned)controller_id_len, (unsigned)controller_ltpk_len,
           (unsigned)controller_sig_len);

  uint8_t controller_x[32];
  hap_hkdf_sha512((const uint8_t *)"Pair-Setup-Controller-Sign-Salt",
                  strlen("Pair-Setup-Controller-Sign-Salt"), srp_key,
                  srp_key_len,
                  (const uint8_t *)"Pair-Setup-Controller-Sign-Info",
                  strlen("Pair-Setup-Controller-Sign-Info"), controller_x,
                  sizeof(controller_x));

  size_t controller_info_len = 0;
  memcpy(controller_info + controller_info_len, controller_x,
         sizeof(controller_x));
  controller_info_len += sizeof(controller_x);
  memcpy(controller_info + controller_info_len, controller_id,
         controller_id_len);
  controller_info_len += controller_id_len;
  memcpy(controller_info + controller_info_len, controller_ltpk,
         sizeof(controller_ltpk));
  controller_info_len += sizeof(controller_ltpk);

  ESP_LOGI(TAG, "M5 verifying controller signature (%u B info)...",
           (unsigned)controller_info_len);
  if (crypto_sign_verify_detached(controller_sig, controller_info,
                                  controller_info_len, controller_ltpk) != 0) {
    ESP_LOGE(TAG, "M5 controller signature verification failed");
    pair_setup_send_error(output, output_capacity, output_len, PAIR_SETUP_M6,
                          TLV_ERROR_AUTHENTICATION);
    goto done;
  }
  ESP_LOGI(TAG, "M5 controller pairing OK (id='%.*s', LTPK=%02x%02x...)",
           (int)controller_id_len, (const char *)controller_id,
           controller_ltpk[0], controller_ltpk[1]);

  /* M6：配件用自己的 Ed25519 长期密钥签名
   * (AccessoryX || accessory_id || AccessoryLTPK)，加密后回给 iOS。 */
  uint8_t accessory_x[32];
  hap_hkdf_sha512((const uint8_t *)"Pair-Setup-Accessory-Sign-Salt",
                  strlen("Pair-Setup-Accessory-Sign-Salt"), srp_key,
                  srp_key_len,
                  (const uint8_t *)"Pair-Setup-Accessory-Sign-Info",
                  strlen("Pair-Setup-Accessory-Sign-Info"), accessory_x,
                  sizeof(accessory_x));

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char accessory_id[18];
  int accessory_id_len =
      snprintf(accessory_id, sizeof(accessory_id),
               "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3],
               mac[4], mac[5]);
  if (accessory_id_len <= 0) {
    pair_setup_send_error(output, output_capacity, output_len, PAIR_SETUP_M6,
                          TLV_ERROR_UNKNOWN);
    goto done;
  }

  size_t accessory_info_len = 0;
  memcpy(accessory_info + accessory_info_len, accessory_x,
         sizeof(accessory_x));
  accessory_info_len += sizeof(accessory_x);
  memcpy(accessory_info + accessory_info_len, accessory_id,
         (size_t)accessory_id_len);
  accessory_info_len += (size_t)accessory_id_len;
  memcpy(accessory_info + accessory_info_len, session->device_public_key,
         HAP_ED25519_PUBLIC_KEY_SIZE);
  accessory_info_len += HAP_ED25519_PUBLIC_KEY_SIZE;

  uint8_t accessory_sig[crypto_sign_BYTES];
  ESP_LOGI(TAG, "M6 signing accessory info (%u B)...",
           (unsigned)accessory_info_len);
  crypto_sign_detached(accessory_sig, NULL, accessory_info, accessory_info_len,
                       session->device_secret_key);

  tlv8_encoder_t sub_enc;
  tlv8_encoder_init(&sub_enc, sub_tlv, 256);
  tlv8_encode(&sub_enc, TLV_TYPE_IDENTIFIER, (const uint8_t *)accessory_id,
              (size_t)accessory_id_len);
  tlv8_encode(&sub_enc, TLV_TYPE_PUBLIC_KEY, session->device_public_key,
              HAP_ED25519_PUBLIC_KEY_SIZE);
  tlv8_encode(&sub_enc, TLV_TYPE_SIGNATURE, accessory_sig,
              sizeof(accessory_sig));

  uint8_t nonce6[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '6'};
  unsigned long long encrypted_out_len = 0;
  if (crypto_aead_chacha20poly1305_ietf_encrypt(
          encrypted_out, &encrypted_out_len, sub_tlv,
          tlv8_encoder_size(&sub_enc), NULL, 0, NULL, nonce6, setup_key) != 0) {
    ESP_LOGE(TAG, "M6 encryption failed");
    pair_setup_send_error(output, output_capacity, output_len, PAIR_SETUP_M6,
                          TLV_ERROR_UNKNOWN);
    goto done;
  }

  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_SETUP_M6);
  tlv8_encode(&enc, TLV_TYPE_ENCRYPTED_DATA, encrypted_out,
              (size_t)encrypted_out_len);
  *output_len = tlv8_encoder_size(&enc);
  session->pair_setup_state = PAIR_SETUP_M6;
  ESP_LOGI(TAG, "M6: accessory proof sent (%u B)", (unsigned)*output_len);

done:
  free(work);
  return ESP_OK;
}
