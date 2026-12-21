idf_component_register(
	SRCS "main.c" "siga_alto_interlock.cpp" "signal_screens.cpp"
	INCLUDE_DIRS "."
	REQUIRES led_panel DS3231 DS18B20 esp_driver_uart
	PRIV_REQUIRES esp_driver_gpio esp_timer
)

target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)