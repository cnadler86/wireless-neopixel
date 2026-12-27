idf_component_register(
    SRCS
        "app_main.cpp"
        "app_config.c"
        "led_controller.c"
        "timer_manager.c"
        "button_handler.c"
        "wifi_manager.c"
        "matter_bridge.cpp"
        "github_ota.c"
        "web_server.c"
    INCLUDE_DIRS "."
    EMBED_FILES
        "web/index.html"
        "web/config.html"
        "web/setup.html"
)
