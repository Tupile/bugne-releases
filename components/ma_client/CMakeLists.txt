# ma_client: browse and play a Music Assistant library with an account token.
# ma_parse.c is pure (host-tested); ma_fetch.c owns the task and the HTTP calls.
idf_component_register(
    SRCS "ma_parse.c" "ma_fetch.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES config_store board decode source_sendspin http_util esp_http_client esp-tls mbedtls espressif__cjson
)
