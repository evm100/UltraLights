set(srcs)
if(CONFIG_UL_PROGRAM_ENABLE)
    list(APPEND srcs "src/ul_program.c" "src/ul_program_logic.c")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES ul_contract
    PRIV_REQUIRES ul_core esp_event esp_timer log
    WHOLE_ARCHIVE
)
