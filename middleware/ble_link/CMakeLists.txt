idf_component_register(SRCS "ble_link.c" "ble_link_file.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bt
                       PRIV_REQUIRES esp_timer)
