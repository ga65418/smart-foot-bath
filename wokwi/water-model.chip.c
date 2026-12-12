#include "wokwi-api.h"
#include <stdint.h>
#include <stdlib.h>

typedef struct {
  pin_t heat;
  uint32_t ambient;
  uint32_t fault;
  float temperature;
  uint16_t sample;
  uint8_t byte_index;
} water_model_t;

// Run the water model independently of the Pico, every 100 ms.
static void update_water(void *user_data) {
  water_model_t *water = user_data;
  const float ambient = attr_read_float(water->ambient);
  const float heat = pin_read(water->heat) ? 1.40f : 0.0f;
  water->temperature += 0.1f * (heat - 0.027f * (water->temperature - ambient));
}

// I2C address 0x48. Read a big-endian value in tenths of a degree C.
static bool sensor_connect(void *user_data, uint32_t address, bool read) {
  water_model_t *water = user_data;
  if (!read || attr_read(water->fault)) return false;
  water->sample = (uint16_t)(water->temperature * 10.0f + 0.5f);
  water->byte_index = 0;
  return true;
}

static uint8_t sensor_read(void *user_data) {
  water_model_t *water = user_data;
  return water->byte_index++ == 0 ? water->sample >> 8 : water->sample & 0xff;
}

void chip_init(void) {
  water_model_t *water = calloc(1, sizeof(*water));
  water->heat = pin_init("HEAT", INPUT_PULLDOWN);
  water->ambient = attr_init_float("ambient", 24.0f);
  water->fault = attr_init("sensorFault", 0);
  water->temperature = attr_read_float(water->ambient);
  const i2c_config_t bus = {
    .address = 0x48,
    .scl = pin_init("SCL", INPUT_PULLUP),
    .sda = pin_init("SDA", INPUT_PULLUP),
    .connect = sensor_connect,
    .read = sensor_read,
    .user_data = water,
  };
  i2c_init(&bus);
  const timer_config_t timer = { .callback = update_water, .user_data = water };
  timer_start(timer_init(&timer), 100000, true);
}
