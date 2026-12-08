# 相依固定宣告：IDF 展開相依時還讀不到 Kconfig
set(srcs "")
if(CONFIG_MEOWKIT_DUALBOOT)
    set(srcs "meowkit_dualboot.c")
endif()
idf_component_register(SRCS ${srcs}
                       PRIV_REQUIRES nvs_flash esp_driver_gpio app_update esp_partition
                       WHOLE_ARCHIVE)
if(CONFIG_MEOWKIT_DUALBOOT)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=nvs_flash_init"
        "-Wl,--wrap=nvs_flash_init_partition"
        "-Wl,--wrap=nvs_flash_erase"
        "-Wl,--wrap=nvs_open"
        "-Wl,--wrap=nvs_open_from_partition")
endif()
