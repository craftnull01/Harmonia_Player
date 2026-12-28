# Wi-Fi 传歌独立组件：只在飞地固件的「Wi-Fi 传歌」页面启动 SoftAP + HTTP 服务。
# 独立注册可显式声明 esp_http_server 依赖，同时保留 main 自动依赖其它组件的旧行为。
idf_component_register(
    SRCS "harmonia_wifi_transfer.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_http_server
        esp_wifi
        esp_netif
        esp_event
        fatfs
        mbedtls
        lwip
)
