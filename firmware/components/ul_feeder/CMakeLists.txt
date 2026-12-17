set(srcs)
if(CONFIG_UL_FEEDER_ENABLE)
    list(APPEND srcs "src/ul_feeder.c" "src/ul_feeder_logic.c" "src/feeder_motion.c")
    if(CONFIG_UL_FEEDER_BRINGUP)
        list(APPEND srcs "src/feeder_bringup.c")
    endif()
endif()

# Requirements are resolved before Kconfig values exist, so console is always
# listed; nothing from it is linked unless the bring-up console is enabled.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES ul_contract
    PRIV_REQUIRES ul_core ul_board esp_driver_gpio esp_driver_gptimer nvs_flash esp_timer log console
    WHOLE_ARCHIVE
)
