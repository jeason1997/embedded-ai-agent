#pragma once
#include "lua.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"

typedef struct {
    int input, output, safe, sda, scl, address, pwm, clk, mosi, miso, cs;
} pins_t;
typedef struct {
    pins_t pins;
    bool live, claimed, spi_bus, pwm_ready;
    int calls;
    int64_t deadline;
    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t dev;
    spi_device_handle_t spi;
} io_t;
bool io_valid(const pins_t *);
bool io_available(const pins_t *);
bool io_open(io_t *);
int io_level(const io_t *);
void io_close(io_t *);
void io_register(lua_State *, io_t *);
