if(CONFIG_MYFISH_I2C_SCAN)
  zephyr_library()
  zephyr_library_sources(src/i2c_scan.c)
endif()
