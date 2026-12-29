#include "harmonia_wifi_transfer.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harmonia_wifi_transfer_web.h"

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_vfs_fat.h"
#include "esp_wifi.h"

static const char *TAG = "wifi_transfer";

/*
 * 安全飞地无线传歌后端。
 *
 * 设计要点：
 *  - 只用一个 HTTP 服务器任务和一个小缓冲：上传边收边写，不在 RAM 里缓存整首歌。
 *  - /list 浏览 SD 卡全部内容（目录 + 文件），网页端可逐级切换目录；
 *    浏览到的目录即传歌目标，上传默认写入该目录（未选择时为根目录）。
 *  - 上传先写目标目录临时文件，完整收完再 rename；断线/失败/服务关闭都会清理半成品。
 *  - 目的地严格限制在 mount_point 之下的普通目录与文件名内，不接受绝对路径、
 *    上级目录穿越、隐藏文件、FAT 保留字符或不支持的扩展名；不覆盖同名文件。
 *  - Wi-Fi 配置只驻留 RAM，绝不写/擦除 NVS；关闭页面时同时停止 HTTP 与射频。
 */

#define WT_NAME_MAX       160
#define WT_QUERY_MAX      560
#define WT_RAW_NAME_MAX   512
#define WT_PATH_MAX       520
#define WT_REL_MAX        400
#define WT_JSON_MAX       1024
#define WT_UPLOAD_CHUNK   8192
#define WT_MAX_UPLOAD     ((uint64_t)1u << 30)   /* 单文件上限 1 GiB */
#define WT_TEMP_NAME      ".harmonia_upload.part"

static httpd_handle_t s_httpd = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_running = false;
static bool s_wifi_inited = false;
static bool s_wifi_started = false;
static volatile bool s_stop_requested = false;
static char s_mount[32] = "/sdcard";

static volatile bool s_uploading = false;
static volatile uint32_t s_upload_received = 0;
static volatile uint32_t s_upload_total = 0;
static volatile uint32_t s_upload_success_count = 0;
static volatile uint32_t s_upload_failure_count = 0;
static char s_upload_name[WT_NAME_MAX + 1];
static char s_upload_final[WT_PATH_MAX];
static char s_upload_temp[WT_PATH_MAX];

static bool wt_is_allowed_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return false;
    }
    return strcasecmp(dot, ".flac") == 0 || strcasecmp(dot, ".mp3") == 0 ||
           strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".aac") == 0 ||
           strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".m4a") == 0 ||
           strcasecmp(dot, ".lrc") == 0;
}

static const char *wt_name_error(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return "文件名为空";
    }
    const size_t n = strlen(name);
    if (n > WT_NAME_MAX) {
        return "文件名过长";
    }
    if (name[0] == '.') {
        return "隐藏文件名不可上传";
    }
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f) {
            return "文件名含控制字符";
        }
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            return "文件名含不支持或危险的字符";
        }
    }
    if (name[n - 1] == ' ' || name[n - 1] == '.') {
        return "文件名不能以空格或点结尾";
    }
    if (!wt_is_allowed_ext(name)) {
        return "仅支持 FLAC / MP3 / WAV / AAC / OGG / M4A / LRC";
    }
    return NULL;
}

static int wt_hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool wt_url_decode(const char *src, char *dst, size_t dst_size)
{
    if (src == NULL || dst == NULL || dst_size == 0) {
        return false;
    }
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '%') {
            const int hi = wt_hex_val(src[i + 1]);
            const int lo = hi >= 0 ? wt_hex_val(src[i + 2]) : -1;
            if (hi < 0 || lo < 0) {
                return false;
            }
            c = (unsigned char)((hi << 4) | lo);
            i += 2;
            if (c == 0) {
                return false;
            }
        } else if (c == '+') {
            c = ' ';
        }
        if (out + 1 >= dst_size) {
            return false;
        }
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
    return out > 0;
}

static bool wt_extract_name(httpd_req_t *req, char *out, size_t out_size,
                            char *raw_out, size_t raw_size)
{
    char query[WT_QUERY_MAX];
    if (httpd_req_get_url_query_len(req) <= 0) {
        return false;
    }
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(query, "name", raw_out, raw_size) != ESP_OK) {
        return false;
    }
    return wt_url_decode(raw_out, out, out_size);
}

/*
 * 校验并规范化“相对目录”：拒绝绝对路径、"."/".."、反斜杠与 FAT 保留字符；
 * 输入为空串代表 SD 卡根目录。返回的 rel 不带首尾 '/'，组件间用 '/' 分隔。
 */
static bool wt_validate_rel(const char *in, char *out, size_t out_size)
{
    if (in == NULL || in[0] == '\0') {
        if (out_size == 0) {
            return false;
        }
        out[0] = '\0';
        return true;
    }
    size_t used = 0;
    const char *p = in;
    while (*p != '\0') {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        const size_t clen = (size_t)(p - start);
        if (clen == 1 && start[0] == '.') {
            return false;
        }
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            return false;
        }
        for (size_t i = 0; i < clen; i++) {
            const unsigned char c = (unsigned char)start[i];
            if (c < 0x20 || c == 0x7f || c == '\\' || c == ':' || c == '*' ||
                c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
                return false;
            }
        }
        if (used + clen + 2 > out_size) {
            return false;
        }
        if (used > 0) {
            out[used++] = '/';
        }
        memcpy(out + used, start, clen);
        used += clen;
    }
    out[used] = '\0';
    return true;
}

/* 从查询串提取某个键的相对目录；无查询串或无该键时视为根目录（返回 true）。 */
static bool wt_extract_rel(httpd_req_t *req, const char *key,
                           char *out, size_t out_size)
{
    out[0] = '\0';
    if (httpd_req_get_url_query_len(req) <= 0) {
        return true;
    }
    char query[WT_QUERY_MAX];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    char raw[WT_RAW_NAME_MAX];
    if (httpd_query_key_value(query, key, raw, sizeof(raw)) != ESP_OK) {
        return true;
    }
    if (raw[0] == '\0') {
        /* 显式空值（如 "/list?path="）同样代表根目录 */
        out[0] = '\0';
        return true;
    }
    char decoded[WT_RAW_NAME_MAX];
    if (!wt_url_decode(raw, decoded, sizeof(decoded))) {
        return false;
    }
    return wt_validate_rel(decoded, out, out_size);
}

/* 拼接挂载点下的路径：rel 为空时生成 "mount/name"，否则 "mount/rel/name"。 */
static bool wt_make_path(char *path, size_t cap, const char *rel, const char *name)
{
    int n;
    if (rel == NULL || rel[0] == '\0') {
        n = snprintf(path, cap, "%s/%s", s_mount, name);
    } else {
        n = snprintf(path, cap, "%s/%s/%s", s_mount, rel, name);
    }
    return n > 0 && (size_t)n < cap;
}

/* 目录名是否可展示/进入（去掉 . 与 ..）。 */
static bool wt_dir_name_ok(const char *name)
{
    return name != NULL && name[0] != '\0' && strcmp(name, ".") != 0 &&
           strcmp(name, "..") != 0;
}

static esp_err_t wt_send_json(httpd_req_t *req, const char *status,
                              const char *json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t wt_send_error(httpd_req_t *req, const char *status,
                               const char *message)
{
    char body[384];
    char escaped[280];
    size_t j = 0;
    if (message == NULL) message = "";
    for (size_t i = 0; message[i] != '\0' && j + 7 < sizeof(escaped); i++) {
        const unsigned char c = (unsigned char)message[i];
        if (c == '"' || c == '\\') {
            escaped[j++] = '\\';
            escaped[j++] = (char)c;
        } else if (c >= 0x20) {
            escaped[j++] = (char)c;
        }
    }
    escaped[j] = '\0';
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", escaped);
    return wt_send_json(req, status, body);
}

/* 上传处理专用：设备端需要知道每次上传最终成功还是失败（含前置校验拒绝）。 */
static esp_err_t wt_upload_error(httpd_req_t *req, const char *status,
                                 const char *message)
{
    s_upload_failure_count++;
    return wt_send_error(req, status, message);
}

static esp_err_t wt_html_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, HARMONIA_WIFI_TRANSFER_HTML,
                           HTTPD_RESP_USE_STRLEN);
}

static esp_err_t wt_favicon_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static size_t wt_json_escape(char *out, size_t cap, const char *s)
{
    static const char hex[] = "0123456789abcdef";
    size_t j = 0;
    for (size_t i = 0; s[i] != '\0' && j + 7 < cap; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c < 0x20) {
            out[j++] = '\\';
            out[j++] = 'u';
            out[j++] = '0';
            out[j++] = '0';
            out[j++] = hex[c >> 4];
            out[j++] = hex[c & 0x0f];
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
    return j;
}

/* 目录列表：/list?path=相对目录，返回该目录下的全部内容（目录在前由前端排序）。 */
static esp_err_t wt_list_get(httpd_req_t *req)
{
    char rel[WT_REL_MAX + 1];
    if (!wt_extract_rel(req, "path", rel, sizeof(rel))) {
        return wt_send_error(req, "400 Bad Request", "目录路径无效");
    }

    char base[WT_PATH_MAX];
    if (!wt_make_path(base, sizeof(base), rel, "")) {
        return wt_send_error(req, "400 Bad Request", "路径过长");
    }
    /* 去掉尾部 '/'：根目录时退回到挂载点本身。 */
    size_t base_len = strlen(base);
    if (base_len > 1 && base[base_len - 1] == '/') {
        base[base_len - 1] = '\0';
    }

    DIR *dir = opendir(base);
    if (dir == NULL) {
        ESP_LOGW(TAG, "opendir(%s) failed: errno=%d", base, errno);
        return wt_send_error(req, "404 Not Found", "目录不存在或不可访问");
    }

    char parent[WT_REL_MAX + 1];
    strlcpy(parent, rel, sizeof(parent));
    char *slash = strrchr(parent, '/');
    if (slash != NULL) {
        *slash = '\0';
    } else {
        parent[0] = '\0';
    }

    char head[WT_JSON_MAX];
    const int hn = snprintf(head, sizeof(head), "{\"ok\":true,\"path\":\"%s\",\"parent\":\"%s\",\"entries\":[",
                            rel, parent);
    if (hn <= 0 || (size_t)hn >= sizeof(head)) {
        closedir(dir);
        return wt_send_error(req, "500 Internal Server Error", "路径过长");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr_chunk(req, head);
    bool first = true;
    struct dirent *entry;
    while (err == ESP_OK && (entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (!wt_dir_name_ok(name)) {
            continue;
        }
        char full[WT_PATH_MAX];
        if (!wt_make_path(full, sizeof(full), rel, name)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }
        const bool is_dir = S_ISDIR(st.st_mode);
        if (!is_dir && !S_ISREG(st.st_mode)) {
            continue;
        }
        char item[WT_JSON_MAX];
        const int n = snprintf(item, sizeof(item), "%s{\"name\":\"", first ? "" : ",");
        if (n <= 0 || (size_t)n >= sizeof(item)) {
            continue;
        }
        size_t used = (size_t)n;
        wt_json_escape(item + used, sizeof(item) - used - 80, name);
        used = strlen(item);
        if (is_dir) {
            snprintf(item + used, sizeof(item) - used, "\",\"dir\":true,\"size\":0}");
        } else {
            snprintf(item + used, sizeof(item) - used, "\",\"dir\":false,\"size\":%llu}",
                     (unsigned long long)st.st_size);
        }
        err = httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    closedir(dir);
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, "]}");
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, NULL);
    }
    return err;
}

static esp_err_t wt_delete_handler(httpd_req_t *req)
{
    if (s_uploading) {
        return wt_send_error(req, "409 Conflict", "正在上传，请先等待上传完成");
    }
    char raw[WT_RAW_NAME_MAX];
    char name[WT_NAME_MAX + 1];
    if (!wt_extract_name(req, name, sizeof(name), raw, sizeof(raw))) {
        return wt_send_error(req, "400 Bad Request", "缺少或无效的文件名");
    }
    const char *bad = wt_name_error(name);
    if (bad != NULL) {
        return wt_send_error(req, "400 Bad Request", bad);
    }
    char rel[WT_REL_MAX + 1];
    if (!wt_extract_rel(req, "dir", rel, sizeof(rel))) {
        return wt_send_error(req, "400 Bad Request", "目录路径无效");
    }
    char dir_path[WT_PATH_MAX];
    if (rel[0] != '\0') {
        if (!wt_make_path(dir_path, sizeof(dir_path), rel, "")) {
            return wt_send_error(req, "400 Bad Request", "路径过长");
        }
        size_t dl = strlen(dir_path);
        if (dl > 1 && dir_path[dl - 1] == '/') {
            dir_path[dl - 1] = '\0';
        }
        struct stat dst;
        if (stat(dir_path, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
            return wt_send_error(req, "404 Not Found", "目录不存在");
        }
    }
    char path[WT_PATH_MAX];
    if (!wt_make_path(path, sizeof(path), rel, name)) {
        return wt_send_error(req, "400 Bad Request", "路径过长");
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return wt_send_error(req, "404 Not Found", "文件不存在");
    }
    if (unlink(path) != 0) {
        ESP_LOGE(TAG, "delete '%s' failed: errno=%d", name, errno);
        return wt_send_error(req, "500 Internal Server Error", "删除失败，请检查存储卡");
    }
    ESP_LOGI(TAG, "deleted: %s", name);
    return wt_send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t wt_upload_handler(httpd_req_t *req)
{
    if (s_uploading) {
        return wt_upload_error(req, "409 Conflict", "已有上传正在进行");
    }
    if (s_stop_requested) {
        return wt_upload_error(req, "503 Service Unavailable", "传歌服务正在关闭");
    }

    char raw[WT_RAW_NAME_MAX];
    char name[WT_NAME_MAX + 1];
    if (!wt_extract_name(req, name, sizeof(name), raw, sizeof(raw))) {
        return wt_upload_error(req, "400 Bad Request", "缺少或无效的文件名");
    }
    const char *bad = wt_name_error(name);
    if (bad != NULL) {
        return wt_upload_error(req, "400 Bad Request", bad);
    }
    char rel[WT_REL_MAX + 1];
    if (!wt_extract_rel(req, "dir", rel, sizeof(rel))) {
        return wt_upload_error(req, "400 Bad Request", "目录路径无效");
    }
    if (rel[0] != '\0') {
        char dir_path[WT_PATH_MAX];
        if (!wt_make_path(dir_path, sizeof(dir_path), rel, "")) {
            return wt_upload_error(req, "400 Bad Request", "路径过长");
        }
        size_t dl = strlen(dir_path);
        if (dl > 1 && dir_path[dl - 1] == '/') {
            dir_path[dl - 1] = '\0';
        }
        struct stat dst;
        if (stat(dir_path, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
            return wt_upload_error(req, "404 Not Found", "上传目录不存在");
        }
    }
    if (req->content_len <= 0) {
        return wt_upload_error(req, "400 Bad Request", "文件内容为空");
    }
    if ((uint64_t)req->content_len > WT_MAX_UPLOAD) {
        return wt_upload_error(req, "413 Payload Too Large", "单个文件不能超过 1 GiB");
    }

    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(s_mount, NULL, &free_bytes) == ESP_OK &&
        (uint64_t)req->content_len + 512u * 1024u > free_bytes) {
        return wt_upload_error(req, "507 Insufficient Storage", "存储卡剩余空间不足");
    }

    char final_path[WT_PATH_MAX];
    char temp_path[WT_PATH_MAX];
    if (!wt_make_path(final_path, sizeof(final_path), rel, name)) {
        return wt_upload_error(req, "400 Bad Request", "路径过长");
    }
    if (!wt_make_path(temp_path, sizeof(temp_path), rel, WT_TEMP_NAME)) {
        return wt_send_error(req, "500 Internal Server Error", "路径过长");
    }

    struct stat st;
    if (stat(final_path, &st) == 0) {
        return wt_upload_error(req, "409 Conflict", "同名文件已存在，请先删除旧文件");
    }

    void *buf = heap_caps_malloc(WT_UPLOAD_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(WT_UPLOAD_CHUNK);
    }
    if (buf == NULL) {
        return wt_upload_error(req, "500 Internal Server Error", "内存不足");
    }

    if (s_uploading) {
        free(buf);
        return wt_upload_error(req, "409 Conflict", "已有上传正在进行");
    }

    (void)unlink(temp_path);
    FILE *fp = fopen(temp_path, "wb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "open temp upload failed: errno=%d", errno);
        free(buf);
        return wt_upload_error(req, "500 Internal Server Error", "无法写入存储卡");
    }

    strlcpy(s_upload_name, name, sizeof(s_upload_name));
    strlcpy(s_upload_final, final_path, sizeof(s_upload_final));
    strlcpy(s_upload_temp, temp_path, sizeof(s_upload_temp));
    s_upload_total = (uint32_t)req->content_len;
    s_upload_received = 0;
    s_uploading = true;

    ESP_LOGI(TAG, "upload start: %s (%u bytes)", name, (unsigned)req->content_len);

    uint64_t remaining = (uint64_t)req->content_len;
    bool okay = true;
    int timeouts = 0;
    while (remaining > 0) {
        if (s_stop_requested) {
            okay = false;
            break;
        }
        const int want = remaining > WT_UPLOAD_CHUNK ? WT_UPLOAD_CHUNK : (int)remaining;
        const int got = httpd_req_recv(req, buf, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) {
                okay = false;
                break;
            }
            continue;
        }
        if (got <= 0) {
            okay = false;
            break;
        }
        timeouts = 0;
        if (fwrite(buf, 1, (size_t)got, fp) != (size_t)got) {
            ESP_LOGE(TAG, "fwrite upload failed: errno=%d", errno);
            okay = false;
            break;
        }
        remaining -= (uint64_t)got;
        s_upload_received += (uint32_t)got;
    }

    bool flush_ok = fflush(fp) == 0;
    bool close_ok = fclose(fp) == 0;
    okay = okay && remaining == 0 && flush_ok && close_ok;
    if (okay && rename(temp_path, final_path) != 0) {
        ESP_LOGE(TAG, "rename upload failed: errno=%d", errno);
        okay = false;
    }
    if (!okay) {
        (void)unlink(temp_path);
    }
    s_uploading = false;
    s_upload_received = okay ? s_upload_total : 0;
    free(buf);

    if (!okay) {
        ESP_LOGW(TAG, "upload failed: %s", name);
        return wt_upload_error(req, s_stop_requested ? "503 Service Unavailable" : "500 Internal Server Error",
                               s_stop_requested ? "传歌服务已关闭，上传已取消" : "接收中断，未保存");
    }
    ESP_LOGI(TAG, "upload saved: %s (%u bytes)", name, (unsigned)req->content_len);
    s_upload_success_count++;
    return wt_send_json(req, "200 OK", "{\"ok\":true}");
}

static const httpd_uri_t s_uri_root = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = wt_html_get,
};
static const httpd_uri_t s_uri_favicon = {
    .uri = "/favicon.ico",
    .method = HTTP_GET,
    .handler = wt_favicon_get,
};
static const httpd_uri_t s_uri_list = {
    .uri = "/list",
    .method = HTTP_GET,
    .handler = wt_list_get,
};
static const httpd_uri_t s_uri_upload = {
    .uri = "/upload",
    .method = HTTP_POST,
    .handler = wt_upload_handler,
};
static const httpd_uri_t s_uri_delete = {
    .uri = "/delete",
    .method = HTTP_DELETE,
    .handler = wt_delete_handler,
};

/* 启动网页传歌 HTTP 服务（不触碰 Wi-Fi）。失败时不留下 httpd 实例；
   调用方负责在失败时收回已启动的射频。 */
static esp_err_t wt_start_httpd(const char *mount_point)
{
    strlcpy(s_mount, mount_point, sizeof(s_mount));
    s_uploading = false;
    s_upload_received = 0;
    s_upload_total = 0;
    s_upload_success_count = 0;
    s_upload_failure_count = 0;
    s_upload_name[0] = '\0';

    esp_err_t stop_err = ESP_OK;
    if (s_httpd != NULL) {
        stop_err = httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (stop_err != ESP_OK) {
        ESP_LOGW(TAG, "old httpd_stop: %s", esp_err_to_name(stop_err));
        stop_err = ESP_OK;
    }

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.stack_size = 9216;
    hcfg.max_open_sockets = 4;
    hcfg.lru_purge_enable = true;
    hcfg.recv_wait_timeout = 15;
    hcfg.send_wait_timeout = 10;
    hcfg.max_uri_handlers = 8;
    esp_err_t err = httpd_start(&s_httpd, &hcfg);
    if (err == ESP_OK) err = httpd_register_uri_handler(s_httpd, &s_uri_root);
    if (err == ESP_OK) err = httpd_register_uri_handler(s_httpd, &s_uri_favicon);
    if (err == ESP_OK) err = httpd_register_uri_handler(s_httpd, &s_uri_list);
    if (err == ESP_OK) err = httpd_register_uri_handler(s_httpd, &s_uri_upload);
    if (err == ESP_OK) err = httpd_register_uri_handler(s_httpd, &s_uri_delete);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed: %s", esp_err_to_name(err));
        if (s_httpd != NULL) {
            httpd_stop(s_httpd);
            s_httpd = NULL;
        }
        return err;
    }

    s_running = true;
    return ESP_OK;
}

esp_err_t harmonia_wifi_transfer_start(const char *mount_point,
                                       const char *ssid,
                                       const char *password)
{
    if (s_running) {
        return ESP_OK;
    }
    if (mount_point == NULL || ssid == NULL ||
        mount_point[0] == '\0' || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t mp_len = strlen(mount_point);
    const size_t ssid_len = strlen(ssid);
    const size_t pass_len = password != NULL ? strlen(password) : 0;
    if (mp_len >= sizeof(s_mount) - 1 || ssid_len > 31 ||
        (pass_len > 0 && (pass_len < 8 || pass_len > 63))) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *use_pass = password != NULL ? password : "";

    DIR *check = opendir(mount_point);
    if (check == NULL) {
        ESP_LOGE(TAG, "mount '%s' unavailable: errno=%d", mount_point, errno);
        return ESP_ERR_NOT_FOUND;
    }
    closedir(check);

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop init: %s", esp_err_to_name(err));
        return err;
    }
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            ESP_LOGE(TAG, "create default Wi-Fi AP netif failed");
            return ESP_ERR_NO_MEM;
        }
    }

    s_stop_requested = false;
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
        return err;
    }
    s_wifi_inited = true;

    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    memcpy(cfg.ap.ssid, ssid, ssid_len);
    cfg.ap.ssid_len = (uint8_t)ssid_len;
    strlcpy((char *)cfg.ap.password, use_pass, sizeof(cfg.ap.password));
    cfg.ap.channel = 1;
    cfg.ap.authmode = pass_len > 0 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.ap.max_connection = 4;

    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err == ESP_OK) {
        err = esp_wifi_start();
        if (err == ESP_OK) {
            s_wifi_started = true;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi start failed: %s", esp_err_to_name(err));
        if (s_wifi_started) {
            esp_wifi_stop();
            s_wifi_started = false;
        }
        esp_wifi_deinit();
        s_wifi_inited = false;
        return err;
    }

    err = wt_start_httpd(mount_point);
    if (err != ESP_OK) {
        esp_wifi_stop();
        s_wifi_started = false;
        esp_wifi_deinit();
        s_wifi_inited = false;
        return err;
    }

    ESP_LOGI(TAG, "ready: ssid=%s, url=%s, dir=%s", ssid,
             HARMONIA_WIFI_TRANSFER_URL, s_mount);
    return ESP_OK;
}

esp_err_t harmonia_wifi_transfer_start_server_only(const char *mount_point)
{
    if (s_running) {
        return ESP_OK;
    }
    if (mount_point == NULL || mount_point[0] == '\0' ||
        strlen(mount_point) >= sizeof(s_mount) - 1) {
        return ESP_ERR_INVALID_ARG;
    }
    DIR *check = opendir(mount_point);
    if (check == NULL) {
        ESP_LOGE(TAG, "mount '%s' unavailable: errno=%d", mount_point, errno);
        return ESP_ERR_NOT_FOUND;
    }
    closedir(check);

    /* 不触碰 Wi-Fi：STA 已由“连接本地WiFi”建立，HTTP 直接跑在现有网络栈上。 */
    s_stop_requested = false;
    esp_err_t err = wt_start_httpd(mount_point);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "server-only ready: dir=%s", s_mount);
    return ESP_OK;
}

esp_err_t harmonia_wifi_transfer_stop(void)
{
    s_stop_requested = true;
    s_running = false;
    esp_err_t first_err = ESP_OK;
    if (s_httpd != NULL) {
        esp_err_t err = httpd_stop(s_httpd);
        s_httpd = NULL;
        if (err != ESP_OK && first_err == ESP_OK) first_err = err;
    }
    if (s_wifi_started) {
        esp_err_t err = esp_wifi_stop();
        s_wifi_started = false;
        if (err != ESP_OK && first_err == ESP_OK) first_err = err;
    }
    if (s_wifi_inited) {
        esp_err_t err = esp_wifi_deinit();
        s_wifi_inited = false;
        if (err != ESP_OK && first_err == ESP_OK) first_err = err;
    }
    s_uploading = false;
    s_upload_received = 0;
    s_upload_total = 0;
    s_upload_name[0] = '\0';
    ESP_LOGI(TAG, "stopped");
    return first_err;
}

esp_err_t harmonia_wifi_transfer_stop_server_only(void)
{
    s_stop_requested = true;
    s_running = false;
    esp_err_t err = ESP_OK;
    if (s_httpd != NULL) {
        err = httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_uploading = false;
    s_upload_received = 0;
    s_upload_total = 0;
    s_upload_name[0] = '\0';
    ESP_LOGI(TAG, "server-only stopped");
    return err;
}

bool harmonia_wifi_transfer_is_running(void)
{
    return s_running;
}

bool harmonia_wifi_transfer_is_uploading(void)
{
    return s_uploading;
}

void harmonia_wifi_transfer_get_upload_progress(uint32_t *received,
                                                uint32_t *total)
{
    uint32_t rx = s_upload_received;
    uint32_t tx = s_upload_total;
    if (s_uploading && tx > 0 && rx > tx) {
        rx = tx;
    }
    if (received != NULL) *received = rx;
    if (total != NULL) *total = tx;
}

void harmonia_wifi_transfer_get_upload_events(uint32_t *successes,
                                              uint32_t *failures)
{
    if (successes != NULL) *successes = s_upload_success_count;
    if (failures != NULL) *failures = s_upload_failure_count;
}

int harmonia_wifi_transfer_client_count(void)
{
    if (!s_running || !s_wifi_started) {
        return 0;
    }
    wifi_sta_list_t list;
    memset(&list, 0, sizeof(list));
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return 0;
    }
    return (int)list.num;
}
