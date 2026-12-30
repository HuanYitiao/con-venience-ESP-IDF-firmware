idf_component_register(SRCS "bad_apple.c"
                       INCLUDE_DIRS "include"
                       REQUIRES board mcp23017 player st75256 esp_timer freertos)
