#include "harmonia_local_wifi.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lw_crypto.h"
#include "lwip/ip4_addr.h"

static const char *TAG = "harmonia_local_wifi";

/*
 * Wi-Fi 信息文件（优先 SD 卡根目录 info 文件夹；兼容配网方案的根目录文件）：
 *   - wifi.txt：明文输入，每项两行（第一行名称，第二行密码），可多组；
 *     仅剔除行尾 \r\n，保留空格与全部特殊字符，兼容 UTF-8 BOM。
 *   - WiFi：加密输出（无后缀），每项两行（名称 + Base64(AES-128-CBC) 密码）。
 * 首次读取到非空 wifi.txt 后自动加密写入 WiFi 并清空 wifi.txt，
 * 之后开机只读 WiFi 并在 RAM 中解密联网；凭证绝不写入 NVS Flash。
 */
#define LW_WIFI_FILE      "/sdcard/info/wifi.txt"
#define LW_ENC_FILE       "/sdcard/info/WiFi"
#define LW_WIFI_FILE_ROOT "/sdcard/wifi.txt"
#define LW_ENC_FILE_ROOT  "/sdcard/WiFi"
#define LW_SCAN_MAX       30

/* 16 字节 AES-128 密钥与 IV（参考配网方案默认值）。
   ⚠ 写成逐字节字面量：GCC 15 会拒绝 16 字节数组用带 NUL 的字符串初始化。 */
static const uint8_t LW_AES_KEY[16] = {
    'M', 'y', 'S', 'e', 'c', 'r', 'e', 't', 'K', 'e', 'y', '1', '2', '3', '4', '5'
};
static const uint8_t LW_AES_IV[16] = {
    'M', 'y', 'S', 'e', 'c', 'r', 'e', 't', 'I', 'V', '_', '6', '7', '8', '9', '0'
};

static esp_netif_t *s_sta_netif;
static bool s_wifi_inited;
static bool s_wifi_started;
static volatile int s_disconn_reason = -1;

/* ------------------------------------------------------------------ */
/* AES-128-CBC 加密 / 解密（PKCS#7 填充 + Base64，见 lw_crypto.c）      */
/* ------------------------------------------------------------------ */

static esp_err_t lw_encrypt_password(const char *plain, char *b64_out,
                                     size_t out_max_len)
{
    if (out_max_len < 128) {
        return ESP_FAIL;
    }
    return lw_aes_b64_encrypt(LW_AES_KEY, LW_AES_IV, plain, b64_out,
                              out_max_len);
}

static esp_err_t lw_decrypt_password(const char *b64_in, char *plain_out,
                                     size_t out_max_len)
{
    if (out_max_len < 64) {
        return ESP_FAIL;
    }
    return lw_aes_b64_decrypt(LW_AES_KEY, LW_AES_IV, b64_in, plain_out,
                              out_max_len);
}

/* ------------------------------------------------------------------ */
/* 文件解析与流转                                                       */
/* ------------------------------------------------------------------ */

/* 两行一组：第一行名称、第二行密码（encrypted=true 时先 Base64+AES 解密）。 */
static int lw_parse_pairs(const char *path, bool encrypted,
                          harmonia_lw_net_t *nets, int max)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "open %s failed: errno=%d", path, errno);
        return -1;
    }
    char line[160];
    char pending_ssid[33];
    bool have_ssid = false;
    bool first = true;
    int count = 0;

    while (count < max && fgets(line, sizeof(line), f) != NULL) {
        char *s = line;
        if (first) {
            first = false;
            /* 兼容 UTF-8 BOM：剔除第一行开头的 EF BB BF。 */
            if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB &&
                (unsigned char)s[2] == 0xBF) {
                s += 3;
            }
        }
        size_t len = strlen(s);
        while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) {
            s[--len] = '\0';
        }
        if (len == 0) {
            have_ssid = false;   /* 空行分隔组：丢弃未配对的名称 */
            continue;
        }
        if (!have_ssid) {
            if (len > 32) {
                ESP_LOGW(TAG, "ssid too long (%u bytes), skipped", (unsigned)len);
                have_ssid = false;
                continue;
            }
            memcpy(pending_ssid, s, len + 1);
            have_ssid = true;
        } else {
            char pass[64];
            bool ok;
            if (encrypted) {
                ok = (lw_decrypt_password(s, pass, sizeof(pass)) == ESP_OK);
            } else {
                const size_t pl = (len > 63) ? 63 : len;
                memcpy(pass, s, pl);
                pass[pl] = '\0';
                ok = true;
            }
            if (ok) {
                strlcpy(nets[count].ssid, pending_ssid,
                        sizeof(nets[count].ssid));
                strlcpy(nets[count].pass, pass, sizeof(nets[count].pass));
                count++;
            }
            have_ssid = false;
        }
    }
    fclose(f);
    ESP_LOGI(TAG, "parsed %d entry(s) from %s (encrypted=%d)", count, path,
             (int)encrypted);
    return count;
}

static bool lw_file_nonempty(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && st.st_size > 0);
}

static bool lw_file_exists(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0);
}

/*
 * 明文 → 加密流转：读取 plain_path 的明文条目 → 密码 AES-128-CBC + Base64
 * 加密 → 写入 enc_path → 清空 plain_path（"wb" 截断为 0 字节）。
 * 加密文件写入失败时不清空明文，仍用 RAM 中的明文继续连接。
 */
static int lw_flow_encrypt(const char *plain_path, const char *enc_path,
                           harmonia_lw_net_t *nets, int max)
{
    ESP_LOGI(TAG, "%s not empty, encrypting into %s", plain_path, enc_path);
    const int n = lw_parse_pairs(plain_path, false, nets, max);
    if (n <= 0) {
        return n;
    }

    FILE *f_enc = fopen(enc_path, "wb");
    if (f_enc == NULL) {
        ESP_LOGE(TAG, "cannot create %s: errno=%d (keep %s)", enc_path, errno,
                 plain_path);
        return n;
    }
    bool all_ok = true;
    for (int i = 0; i < n; i++) {
        char b64[128] = {0};
        if (lw_encrypt_password(nets[i].pass, b64, sizeof(b64)) != ESP_OK) {
            all_ok = false;
            continue;
        }
        if (fprintf(f_enc, "%s\n%s\n", nets[i].ssid, b64) < 0) {
            all_ok = false;
        }
    }
    if (fflush(f_enc) != 0 || fsync(fileno(f_enc)) != 0) {
        all_ok = false;
    }
    fclose(f_enc);
    if (!all_ok) {
        ESP_LOGE(TAG, "encrypted write incomplete (keep %s)", plain_path);
        return n;
    }
    ESP_LOGI(TAG, "encrypted config saved to %s", enc_path);

    FILE *f_clear = fopen(plain_path, "wb");
    if (f_clear != NULL) {
        (void)fflush(f_clear);
        (void)fsync(fileno(f_clear));
        fclose(f_clear);
        ESP_LOGI(TAG, "%s cleared", plain_path);
    } else {
        ESP_LOGW(TAG, "clear %s failed: errno=%d", plain_path, errno);
    }
    return n;
}

int harmonia_lw_load(harmonia_lw_net_t *nets, int max)
{
    if (nets == NULL || max <= 0) {
        return -1;
    }
    /* 优先级：info/wifi.txt（明文）→ info/WiFi（密文）→
       根目录 wifi.txt（明文，配网方案兼容）→ 根目录 WiFi（密文）。 */
    if (lw_file_nonempty(LW_WIFI_FILE)) {
        return lw_flow_encrypt(LW_WIFI_FILE, LW_ENC_FILE, nets, max);
    }
    if (lw_file_exists(LW_ENC_FILE)) {
        ESP_LOGI(TAG, "wifi.txt empty/missing, reading encrypted %s", LW_ENC_FILE);
        return lw_parse_pairs(LW_ENC_FILE, true, nets, max);
    }
    if (lw_file_nonempty(LW_WIFI_FILE_ROOT)) {
        return lw_flow_encrypt(LW_WIFI_FILE_ROOT, LW_ENC_FILE_ROOT, nets, max);
    }
    if (lw_file_exists(LW_ENC_FILE_ROOT)) {
        ESP_LOGI(TAG, "reading encrypted %s", LW_ENC_FILE_ROOT);
        return lw_parse_pairs(LW_ENC_FILE_ROOT, true, nets, max);
    }
    ESP_LOGW(TAG, "no wifi config found (info/wifi.txt, info/WiFi, "
             "root wifi.txt, root WiFi)");
    return -1;
}

/* ------------------------------------------------------------------ */
/* STA 扫描连接                                                         */
/* ------------------------------------------------------------------ */

#define LW_EVT_STA_START BIT0
#define LW_EVT_CONNECTED  BIT1
#define LW_EVT_GOT_IP     BIT2
#define LW_EVT_DISCONN    BIT3

static void lw_wifi_event_cb(void *arg, esp_event_base_t base, int32_t id,
                             void *data)
{
    EventGroupHandle_t grp = (EventGroupHandle_t)arg;
    if (grp == NULL) {
        return;
    }
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            xEventGroupSetBits(grp, LW_EVT_STA_START);
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            xEventGroupSetBits(grp, LW_EVT_CONNECTED);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *ev =
                (wifi_event_sta_disconnected_t *)data;
            s_disconn_reason = (ev != NULL) ? (int)ev->reason : -1;
            xEventGroupSetBits(grp, LW_EVT_DISCONN);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(grp, LW_EVT_GOT_IP);
    }
}

static void lw_reason_text(int reason, char *out, size_t out_size)
{
    switch (reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        snprintf(out, out_size, "密码错误或信号太弱");
        break;
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
        snprintf(out, out_size, "认证失败（请检查密码）");
        break;
    case WIFI_REASON_NO_AP_FOUND:
        snprintf(out, out_size, "路由器无响应");
        break;
    case WIFI_REASON_ASSOC_LEAVE:
        snprintf(out, out_size, "路由器拒绝接入");
        break;
    default:
        snprintf(out, out_size, "连接被断开（code=%d）", reason);
        break;
    }
}

esp_err_t harmonia_lw_connect(const harmonia_lw_net_t *net,
                              uint32_t timeout_ms,
                              char *ip_out, size_t ip_size,
                              char *err_out, size_t err_size)
{
    if (net == NULL || net->ssid[0] == '\0') {
        if (err_out != NULL && err_size > 0) {
            snprintf(err_out, err_size, "Wi-Fi 名称为空");
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (timeout_ms == 0) {
        timeout_ms = 45000;
    }
    ESP_LOGI(TAG, "connecting to \"%s\" (RAM-only storage)", net->ssid);
    s_disconn_reason = -1;

    /*
     * 重复点击防护：上一次成功连接后射频仍保持在线，此时 Wi-Fi 已初始化，
     * 直接 esp_wifi_init() 会失败（“Wi-Fi 驱动初始化失败”）。
     * - 目标 SSID 与当前已连接一致 → 直接复用，返回当前 IP；
     * - 其他情况（未连接/连接已断/要换网络）→ 先完整收回再全新初始化。
     */
    if (s_wifi_inited) {
        wifi_ap_record_t ap;
        memset(&ap, 0, sizeof(ap));
        const bool same_ap =
            (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) &&
            (strncmp((const char *)ap.ssid, net->ssid, 32) == 0);
        if (same_ap && s_sta_netif != NULL) {
            esp_netif_ip_info_t ip;
            if (ip_out != NULL && ip_size > 0) {
                ip_out[0] = '\0';
                if (esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
                    esp_ip4addr_ntoa(&ip.ip, ip_out, ip_size);
                }
            }
            ESP_LOGI(TAG, "already connected to \"%s\", reuse", net->ssid);
            return ESP_OK;
        }
        ESP_LOGI(TAG, "radio busy/different AP, tearing down before reconnect");
        harmonia_lw_stop();
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        if (err_out != NULL && err_size > 0) {
            snprintf(err_out, err_size, "网络栈初始化失败");
        }
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop init: %s", esp_err_to_name(err));
        if (err_out != NULL && err_size > 0) {
            snprintf(err_out, err_size, "事件循环初始化失败");
        }
        return err;
    }
    if (s_sta_netif == NULL) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        if (s_sta_netif == NULL) {
            ESP_LOGE(TAG, "create default STA netif failed");
            if (err_out != NULL && err_size > 0) {
                snprintf(err_out, err_size, "内存不足");
            }
            return ESP_ERR_NO_MEM;
        }
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
        if (err_out != NULL && err_size > 0) {
            snprintf(err_out, err_size, "Wi-Fi 驱动初始化失败");
        }
        return err;
    }
    s_wifi_inited = true;

    /* 凭证只驻留 RAM，绝不写入 NVS Flash。 */
    (void)esp_wifi_set_storage(WIFI_STORAGE_RAM);

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.sta.ssid, net->ssid, strlen(net->ssid));
    memcpy(wc.sta.password, net->pass, strlen(net->pass));
    /* 不过滤安全模式：交给 STA 与目标 AP 协商（WPA/WPA2/WPA3 均可）。 */
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    EventGroupHandle_t grp = xEventGroupCreate();
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START,
                               lw_wifi_event_cb, grp);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED,
                               lw_wifi_event_cb, grp);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                               lw_wifi_event_cb, grp);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                               lw_wifi_event_cb, grp);

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi STA start failed: %s", esp_err_to_name(err));
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_START,
                                     lw_wifi_event_cb);
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED,
                                     lw_wifi_event_cb);
        esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                     lw_wifi_event_cb);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                     lw_wifi_event_cb);
        vEventGroupDelete(grp);
        memset(&wc, 0, sizeof(wc));
        esp_wifi_deinit();
        s_wifi_inited = false;
        if (err_out != NULL && err_size > 0) {
            snprintf(err_out, err_size, "Wi-Fi 启动失败");
        }
        return err;
    }
    s_wifi_started = true;

    /* 等 STA_START 再继续：连接/扫描都要求 Wi-Fi 任务已就绪。 */
    (void)xEventGroupWaitBits(grp, LW_EVT_STA_START, pdTRUE, pdFALSE,
                              pdMS_TO_TICKS(5000));

    /* 尽力扫描：找到目标 AP 就锁定信道；找不到不阻断（部分环境扫描受限，
       直接盲连更可靠）。 */
    uint16_t nearby = 0;
    bool found_ap = false;
    wifi_scan_config_t scfg = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = { .active = { .min = 100, .max = 300 } },
    };
    if (esp_wifi_scan_start(&scfg, true) == ESP_OK &&
        esp_wifi_scan_get_ap_num(&nearby) == ESP_OK) {
        uint16_t num = nearby;
        if (num > LW_SCAN_MAX) {
            num = LW_SCAN_MAX;
        }
        if (num > 0) {
            wifi_ap_record_t *aps = calloc(num, sizeof(*aps));
            if (aps != NULL &&
                esp_wifi_scan_get_ap_records(&num, aps) == ESP_OK) {
                for (uint16_t i = 0; i < num; i++) {
                    if (strncmp((const char *)aps[i].ssid, net->ssid, 32) == 0) {
                        wc.sta.channel = aps[i].primary;
                        found_ap = true;
                        ESP_LOGI(TAG, "AP found: ch=%u rssi=%d auth=%u "
                                 "(nearby=%u)",
                                 (unsigned)aps[i].primary, aps[i].rssi,
                                 (unsigned)aps[i].authmode, (unsigned)nearby);
                        break;
                    }
                }
            }
            free(aps);
        }
    } else {
        ESP_LOGW(TAG, "scan unavailable, connecting blindly");
    }
    if (wc.sta.channel != 0) {
        (void)esp_wifi_set_config(WIFI_IF_STA, &wc);
    }

    /* 连接 + 最多 3 次重试（与官方 station 示例一致的重试策略）。 */
    esp_err_t res = ESP_FAIL;
    uint32_t remaining = timeout_ms;
    EventBits_t bits = 0;
    for (int attempt = 0; attempt < 3 && remaining > 0; attempt++) {
        err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_connect: %s (attempt %d)",
                     esp_err_to_name(err), attempt + 1);
            res = err;
            break;
        }
        ESP_LOGI(TAG, "connect attempt %d/3", attempt + 1);
        const uint32_t w = remaining < 12000 ? remaining : 12000;
        bits = xEventGroupWaitBits(grp, LW_EVT_GOT_IP | LW_EVT_DISCONN,
                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(w));
        if ((bits & LW_EVT_GOT_IP) != 0) {
            res = ESP_OK;
            break;
        }
        if ((bits & LW_EVT_DISCONN) != 0) {
            ESP_LOGW(TAG, "disconnected: reason=%d (attempt %d)",
                     s_disconn_reason, attempt + 1);
            remaining -= w;
            continue;
        }
        ESP_LOGW(TAG, "attempt %d timed out after %u ms", attempt + 1,
                 (unsigned)w);
        remaining -= w;
        break;
    }

    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_START,
                                 lw_wifi_event_cb);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED,
                                 lw_wifi_event_cb);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                 lw_wifi_event_cb);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                 lw_wifi_event_cb);
    vEventGroupDelete(grp);

    memset(&wc, 0, sizeof(wc));

    if (res == ESP_OK) {
        esp_netif_ip_info_t ip;
        if (ip_out != NULL && ip_size > 0) {
            ip_out[0] = '\0';
            if (esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK) {
                esp_ip4addr_ntoa(&ip.ip, ip_out, ip_size);
            }
        }
        /* 连接成功后关掉省电，避免飞地待机时被路由器断连。 */
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
        ESP_LOGI(TAG, "connected to \"%s\"", net->ssid);
        return ESP_OK;
    }

    if (err_out != NULL && err_size > 0) {
        if ((bits & LW_EVT_DISCONN) != 0 && s_disconn_reason >= 0) {
            lw_reason_text(s_disconn_reason, err_out, err_size);
        } else if (res != ESP_OK && res != ESP_FAIL) {
            snprintf(err_out, err_size, "连接请求发送失败（%s）",
                     esp_err_to_name(res));
        } else if (!found_ap && nearby == 0) {
            snprintf(err_out, err_size,
                     "周围未搜索到任何网络（本机仅支持 2.4G）");
        } else if (!found_ap) {
            snprintf(err_out, err_size,
                     "未搜索到该网络（本机仅支持 2.4G）");
        } else {
            snprintf(err_out, err_size, "连接超时，请靠近路由器重试");
        }
    }
    ESP_LOGW(TAG, "connect \"%s\" failed: reason=%d", net->ssid,
             s_disconn_reason);
    esp_wifi_disconnect();
    esp_wifi_stop();
    s_wifi_started = false;
    esp_wifi_deinit();
    s_wifi_inited = false;
    return ESP_FAIL;
}

void harmonia_lw_stop(void)
{
    if (s_wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_wifi_started = false;
    }
    if (s_wifi_inited) {
        esp_wifi_deinit();
        s_wifi_inited = false;
    }
    if (s_sta_netif != NULL) {
        esp_netif_destroy(s_sta_netif);
        s_sta_netif = NULL;
    }
    ESP_LOGI(TAG, "STA stopped");
}
