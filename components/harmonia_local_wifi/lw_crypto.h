#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 本组件内置的最小 AES-128-CBC + Base64（vendored，无 mbedtls 依赖）。
 * 本工程裁剪后的 IDF mbedtls 已不含 aes.h 公共 API，故自带实现。
 */

/**
 * @brief PKCS#7 填充 + AES-128-CBC 加密 + Base64 编码
 * @param plain     明文（1..63 字节，允许空格与任意特殊字符）
 * @param b64_out   输出 Base64 文本（调用方保证 >= 128 字节）
 * @param cap       b64_out 容量
 */
esp_err_t lw_aes_b64_encrypt(const uint8_t key[16], const uint8_t iv[16],
                             const char *plain, char *b64_out, size_t cap);

/**
 * @brief Base64 解码 + AES-128-CBC 解密 + PKCS#7 去填充
 * @param b64_in    Base64 密文
 * @param plain_out 输出明文（调用方保证 >= 64 字节）
 * @param cap       plain_out 容量
 */
esp_err_t lw_aes_b64_decrypt(const uint8_t key[16], const uint8_t iv[16],
                             const char *b64_in, char *plain_out, size_t cap);

#ifdef __cplusplus
}
#endif
