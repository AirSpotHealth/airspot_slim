cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(airspot_slim)

if(NOT CONFIG_SOC_NRF54L15_CPUAPP OR NOT CONFIG_BOOTLOADER_MCUBOOT)
  message(FATAL_ERROR "Build with sysbuild: MCUboot is required for wireless updates")
endif()

# =============================================================================
# Main Application
# =============================================================================
target_sources(app PRIVATE src/main.c src/services/ota_service.c src/services/health_service.c src/services/diagnostics.c)

# =============================================================================
# Drivers
# =============================================================================
target_sources(app PRIVATE src/drivers/button_driver.c)
target_sources(app PRIVATE src/drivers/led_driver.c)
target_sources(app PRIVATE src/drivers/i2c_bus.c)
target_sources(app PRIVATE src/drivers/sht40.c)
target_sources(app PRIVATE src/drivers/lps22hh.c)
target_sources(app PRIVATE src/drivers/stcc4.c)
target_sources(app PRIVATE src/drivers/battery.c)
target_sources(app PRIVATE src/drivers/qi_charger.c)
target_sources(app PRIVATE src/drivers/npm_status.c)
target_sources(app PRIVATE src/drivers/spi_flash.c)

# =============================================================================
# Services
# =============================================================================
target_sources(app PRIVATE src/services/ble_service.c)
target_sources(app PRIVATE src/services/battery_monitor.c src/services/device_identity.c)
target_sources(app PRIVATE src/services/factory_test.c)
target_sources(app PRIVATE src/services/airspot_nus.c)
target_sources(app PRIVATE src/services/protocol.c)
target_sources(app PRIVATE src/services/software_asc.c)
if(CONFIG_AIRSPOT_SENSOR_NATIVE_ONLY)
  target_sources(app PRIVATE src/services/native_calibration_service.c)
else()
  target_sources(app PRIVATE src/services/calibration_service.c)
endif()
target_sources(app PRIVATE src/services/sensor_manager.c src/services/settling.c src/services/conditioning.c)
if(CONFIG_AIRSPOT_NATIVE_TEST_MODES)
  target_sources(app PRIVATE src/services/initial_settling.c)
endif()
target_sources(app PRIVATE src/services/user_settings.c)
target_sources(app PRIVATE src/services/data_log.c src/services/history_events.c src/services/fatal_history.c)
target_sources(app PRIVATE src/services/ble_mode_service.c)
target_sources(app PRIVATE src/services/power_manager.c)
target_sources(app PRIVATE src/services/led_indicator.c)

# Mesh sensor (only when BT_MESH is enabled)
if(CONFIG_BT_MESH)
  target_sources(app PRIVATE src/services/mesh_sensor.c)
endif()

# =============================================================================
# Include Directories
# =============================================================================
target_include_directories(app PRIVATE include)
