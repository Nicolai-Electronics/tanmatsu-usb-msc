idf_component_register(
	SRCS
		"main.c"
		"host_state.c"
		"screen.c"
	PRIV_REQUIRES
		esp_lcd
		fatfs
		nvs_flash
		badge-bsp
	INCLUDE_DIRS
		"."
	EMBED_FILES
		"resources/sd64.png"
		"resources/chip64.png"
)

# Callbacks implemented by esp_tinyusb that the app extends, see main.c
target_link_options(${COMPONENT_LIB} INTERFACE
	"-Wl,--wrap=tud_msc_test_unit_ready_cb"
	"-Wl,--wrap=tud_msc_read10_cb"
	"-Wl,--wrap=tud_msc_write10_cb"
)

idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-variable" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-const-variable" APPEND)
