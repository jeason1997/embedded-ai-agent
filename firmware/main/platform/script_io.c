#include "script_io.h"
#include "esp_timer.h"
#include <string.h>
#include "lauxlib.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "device_config.h"
#include AGENT_BOARD_HEADER

// All resource ownership changes run on the Lua worker.
static uint64_t occupied;
static bool i2c_owned, spi_owned, pwm_owned;
// The peripheral may still own the buffers after a timeout. Quarantine
// SPI until reset rather than freeing an in-flight transaction.
static bool spi_pending;
static spi_transaction_t tr;
static uint8_t tx_spi[32],rx_spi[32];

static uint64_t mask(const pins_t *p)
{
    int pins[] = {p->input,p->output,p->sda,p->scl,p->pwm,p->clk,p->mosi,p->miso,p->cs};
    uint64_t bits = 0;
    for (unsigned i=0; i<sizeof(pins)/sizeof(*pins); ++i) {
        int n = pins[i];
        if (n == -1) continue;
#if CONFIG_IDF_TARGET_ESP32C3
        if (n < 0 || n > 10 || n == 2 || (n == 8 && i != 1) || n == 9) return UINT64_MAX;
#else
        if (n < 4 || n > 18) return UINT64_MAX;
#endif
#if (defined(AGENT_I2S_OVERRIDE) && AGENT_I2S_OVERRIDE) || (!defined(AGENT_I2S_OVERRIDE) && AUDIO_I2S_ENABLED)
        if (n==I2S_MIC_BCLK_GPIO || n==I2S_MIC_WS_GPIO || n==I2S_MIC_DIN_GPIO ||
            n==I2S_SPK_BCLK_GPIO || n==I2S_SPK_WS_GPIO || n==I2S_SPK_DOUT_GPIO) return UINT64_MAX;
#endif
        if (bits & (1ULL<<n)) return UINT64_MAX;
        bits |= 1ULL<<n;
    }
    return bits;
}

bool io_valid(const pins_t *p)
{
    return mask(p)!=UINT64_MAX && !(p->output>=0 && p->pwm>=0) && (p->safe==0 || p->safe==1) &&
        (p->sda==-1 ? p->scl==-1 && p->address==-1 :
         p->scl>=0 && p->address>=8 && p->address<120) &&
        (p->clk==-1 ? p->mosi==-1 && p->miso==-1 && p->cs==-1 :
         p->mosi>=0 && p->miso>=0 && p->cs>=0);
}

void io_close(io_t *io)
{
    if (!io->claimed) return;
    pins_t p = io->pins;
    if (io->pwm_ready) ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    if (io->dev) i2c_master_bus_rm_device(io->dev);
    if (io->bus) i2c_del_master_bus(io->bus);
    if (io->spi && !spi_pending) spi_bus_remove_device(io->spi);
    if (io->spi_bus && !spi_pending) spi_bus_free(SPI2_HOST);
    uint64_t bits = mask(&p);
    if (spi_pending && p.clk>=0)
        bits &= ~((1ULL<<p.clk)|(1ULL<<p.mosi)|(1ULL<<p.miso)|(1ULL<<p.cs));
    for (int i=0;i< GPIO_NUM_MAX;i++)
        if ((bits & (1ULL<<i)) && i!=p.output && i!=p.pwm) gpio_reset_pin(i);
    if (p.output>=0) gpio_set_level(p.output,p.safe);
    if (p.sda>=0) i2c_owned=false;
    if (p.clk>=0 && !spi_pending) spi_owned=false;
    if (p.pwm>=0) pwm_owned=false;
    occupied &= ~bits;
    *io=(io_t){0};
}

#define CHECK(x) do { if ((x)!=ESP_OK) goto fail; } while (0)
bool io_available(const pins_t *p)
{
    return io_valid(p) && !(occupied & mask(p)) && !(p->sda>=0 && i2c_owned) &&
        !(p->clk>=0 && spi_owned) && !(p->pwm>=0 && pwm_owned);
}

bool io_open(io_t *io)
{
    pins_t p=io->pins;
    if (!io_available(&p)) return false;
    io->claimed=true;
    occupied |= mask(&p);
    if (p.input>=0) CHECK(gpio_set_direction(p.input, GPIO_MODE_INPUT));
    if (p.output>=0) {
        // Select the GPIO matrix even when a previous owner used PWM.
        CHECK(gpio_reset_pin(p.output));
        CHECK(gpio_set_level(p.output,p.safe));
        CHECK(gpio_set_direction(p.output, GPIO_MODE_INPUT_OUTPUT));
    }
    if (p.sda>=0) {
        i2c_owned=true;
        i2c_master_bus_config_t b={.i2c_port=0,.sda_io_num=p.sda,.scl_io_num=p.scl,
            .clk_source=I2C_CLK_SRC_DEFAULT,.glitch_ignore_cnt=7,.flags.enable_internal_pullup=true};
        i2c_device_config_t d={.device_address=p.address,.scl_speed_hz=100000};
        CHECK(i2c_new_master_bus(&b,&io->bus));
        CHECK(i2c_master_bus_add_device(io->bus,&d,&io->dev));
    }
    if (p.pwm>=0) {
        pwm_owned=true;
        ledc_timer_config_t t={.speed_mode=LEDC_LOW_SPEED_MODE,.duty_resolution=LEDC_TIMER_10_BIT,
            .timer_num=LEDC_TIMER_0,.freq_hz=1000,.clk_cfg=LEDC_AUTO_CLK};
        ledc_channel_config_t c={.gpio_num=p.pwm,.speed_mode=LEDC_LOW_SPEED_MODE,
            .channel=LEDC_CHANNEL_0,.timer_sel=LEDC_TIMER_0};
        CHECK(ledc_timer_config(&t));
        CHECK(ledc_channel_config(&c));
        io->pwm_ready=true;
    }
    if (p.clk>=0) {
        spi_owned=true;
        spi_bus_config_t b={.mosi_io_num=p.mosi,.miso_io_num=p.miso,.sclk_io_num=p.clk,
            .quadwp_io_num=-1,.quadhd_io_num=-1};
        spi_device_interface_config_t d={.clock_speed_hz=1000000,.spics_io_num=p.cs,.queue_size=1};
        CHECK(spi_bus_initialize(SPI2_HOST,&b,SPI_DMA_DISABLED));
        io->spi_bus=true;
        CHECK(spi_bus_add_device(SPI2_HOST,&d,&io->spi));
    }
    io->live=true;
    return true;
fail:
    io_close(io);
    return false;
}

int io_level(const io_t *io)
{
    return io->live && io->pins.output>=0 ? gpio_get_level(io->pins.output) : -1;
}

static int number(lua_State *L,int idx,int max)
{
    lua_Integer v=luaL_checkinteger(L,idx);
    if (v<0 || v>max) return luaL_error(L,"out of range");
    return (int)v;
}

static int call(lua_State *L)
{
    io_t *io=lua_touserdata(L,lua_upvalueindex(1));
    int op=lua_tointeger(L,lua_upvalueindex(2));
    if (++io->calls>4) return luaL_error(L,"IO budget");
    if (!io->live) {
        if (op>=3) {
            luaL_checktype(L,1,LUA_TTABLE);
            size_t n=lua_rawlen(L,1);
            if (n>32) return luaL_error(L,"TX exceeds 32 bytes including control; split transfers");
            int count=op==3 ? number(L,2,32) : n;
            if (!n && !count) return luaL_error(L,"empty transfer");
        }
        return lua_yield(L,0);
    }
    pins_t p=io->pins;
    if ((op==0 && p.input<0) || (op==1 && p.output<0) || (op==2 && !io->pwm_ready) ||
        (op==3 && !io->dev) || (op==4 && !io->spi))
        return luaL_error(L,"resource unbound; inspect script.bindings before install");
    esp_err_t rc=ESP_FAIL;
    if (op==0 && p.input>=0) {
        lua_pushinteger(L,gpio_get_level(p.input));
        return 1;
    }
    if (op==1 && p.output>=0) rc=gpio_set_level(p.output,number(L,1,1));
    else if (op==2 && io->pwm_ready)
        rc=ledc_set_duty_and_update(LEDC_LOW_SPEED_MODE,LEDC_CHANNEL_0,number(L,1,1023),0);
    else if ((op==3 && io->dev) || (op==4 && io->spi)) {
        uint8_t tx[32],rx[32];
        luaL_checktype(L,1,LUA_TTABLE);
        size_t n=lua_rawlen(L,1);
        if (n>32) return luaL_error(L,"TX length");
        for (int i=0;i<n;i++) {
            lua_rawgeti(L,1,i+1);
            tx[i]=number(L,-1,255);
            lua_pop(L,1);
        }
        int count=op==3 ? number(L,2,32) : n;
        if (!n && !count) return luaL_error(L,"empty transfer");
        if (op==4) {
            memcpy(tx_spi,tx,n);
            tr=(spi_transaction_t){.length=n*8,.tx_buffer=tx_spi,.rx_buffer=rx_spi};
            rc=spi_device_queue_trans(io->spi,&tr,pdMS_TO_TICKS(20));
            if (rc==ESP_OK) {
                spi_pending=true;
                spi_transaction_t *done=NULL;
                rc=spi_device_get_trans_result(io->spi,&done,pdMS_TO_TICKS(20));
                if (rc==ESP_OK) {
                    spi_pending=false;
                    memcpy(rx,rx_spi,n);
                }
            }
        } else if (!n) rc=i2c_master_receive(io->dev,rx,count,20);
        else if (!count) rc=i2c_master_transmit(io->dev,tx,n,20);
        else rc=i2c_master_transmit_receive(io->dev,tx,n,rx,count,20);
        if (rc==ESP_OK) {
            lua_createtable(L,count,0);
            for (int i=0;i<count;i++) {
                lua_pushinteger(L,rx[i]);
                lua_rawseti(L,-2,i+1);
            }
            return 1;
        }
    }
    if (rc!=ESP_OK) return luaL_error(L,"IO failed: %s",esp_err_to_name(rc));
    if (op==1 || op==2) io->deadline=esp_timer_get_time()+5000000;
    return 0;
}

void io_register(lua_State *L, io_t *io)
{
    const char *names[]={"read","write","pwm","i2c","spi"};
    for (int i=0;i<5;i++) {
        lua_pushlightuserdata(L,io);
        lua_pushinteger(L,i);
        lua_pushcclosure(L,call,2);
        lua_setfield(L,-2,names[i]);
    }
}
