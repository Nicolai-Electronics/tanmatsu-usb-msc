idf_component_register(
	SRCS
		"main.c"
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

idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-variable" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=unused-const-variable" APPEND)
