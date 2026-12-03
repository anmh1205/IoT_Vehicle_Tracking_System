idf_component_register(
    SRCS "src/portal_task.c" "src/portal_security.c" "src/portal_dns.c" "src/portal_network.c" "src/portal_http.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES ivts-core
    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server lwip platform freertos
    EMBED_TXTFILES "web/index.html"
)
