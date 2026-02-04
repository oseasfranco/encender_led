# See the build system documentation in IDF programming guide
# for more information about component CMakeLists.txt files.

set(EXTRA_REQUIRES "")
if(CONFIG_APP_OTA_ENABLE)
    list(APPEND EXTRA_REQUIRES esp_https_ota)
endif()

idf_component_register(
    SRCS main.c
    INCLUDE_DIRS .
    REQUIRES ${EXTRA_REQUIRES}
)
