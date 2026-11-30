idf_component_register(
    SRCS "web_config.c"
    INCLUDE_DIRS "include"
    EMBED_FILES "www/index.html" "www/login.html"
    PRIV_REQUIRES ma_client esp_http_server espressif__cjson esp_system esp_hw_support app_update config_store board net logstore ui source_sd library memo playlist podcast esp_https_ota mbedtls esp_timer esp_wifi espcoredump
)
