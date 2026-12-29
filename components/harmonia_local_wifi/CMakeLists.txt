# Wi-Fi 本地连接独立组件：飞地「连接本地WiFi」后端。
# 独立注册可显式声明 esp_wifi 依赖；AES/Base64 为组件内置实现（lw_crypto.c），
# 不依赖 mbedtls（本工程裁剪后的 mbedtls 已不含 aes.h 公共 API）。
idf_component_register(
    SRCS "harmonia_local_wifi.c"
         "lw_crypto.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_wifi
        esp_netif
        esp_event
        lwip
)
