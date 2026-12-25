/* Bring-up helper (test firmware only). Every 3 s: check D0-D10 for shorts,
 * scan xiao_i2c, log the result on the USB console.
 * Opening the log port at 1200 baud reboots into the UF2 bootloader.
 * SPDX-License-Identifier: MIT */
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <hal/nrf_gpio.h>
#include <hal/nrf_saadc.h>

LOG_MODULE_REGISTER(myfish_scan, LOG_LEVEL_INF);

#define IOEX_ADDR 0x20
#define UF2_MAGIC 0x57 /* GPREGRET value of the Adafruit nRF52 bootloader */

static const struct device *const bus = DEVICE_DT_GET(DT_NODELABEL(xiao_i2c));
static const struct device *const console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static const struct gpio_dt_spec ioex_int =
    GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ioex_int_gpios);

static const struct {
    const char *name;
    uint32_t pin;
} pins[] = {
    {"D0 INT", NRF_GPIO_PIN_MAP(0, 2)},    {"D1 X", NRF_GPIO_PIN_MAP(0, 3)},
    {"D2 Y", NRF_GPIO_PIN_MAP(0, 28)},     {"D3 VSTICK", NRF_GPIO_PIN_MAP(0, 29)},
    {"D4 SDA", NRF_GPIO_PIN_MAP(0, 4)},    {"D5 SCL", NRF_GPIO_PIN_MAP(0, 5)},
    {"D6 NSS", NRF_GPIO_PIN_MAP(1, 11)},   {"D7 SPIINT", NRF_GPIO_PIN_MAP(1, 12)},
    {"D8 SCK", NRF_GPIO_PIN_MAP(1, 13)},   {"D9 MISO", NRF_GPIO_PIN_MAP(1, 14)},
    {"D10 MOSI", NRF_GPIO_PIN_MAP(1, 15)},
    /* controls: never leave the XIAO module, must read 1 with a pull-up */
    {"ctl P1.02", NRF_GPIO_PIN_MAP(1, 2)},
    {"ctl P1.05", NRF_GPIO_PIN_MAP(1, 5)},
};
#define NP ARRAY_SIZE(pins)

static bool read_after(uint32_t pin, nrf_gpio_pin_pull_t pull) {
    nrf_gpio_cfg_input(pin, pull);
    k_busy_wait(50);
    return nrf_gpio_pin_read(pin);
}

static void drive(uint32_t pin, uint32_t level) {
    nrf_gpio_pin_write(pin, level);
    nrf_gpio_cfg(pin, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_CONNECT, NRF_GPIO_PIN_NOPULL,
                 NRF_GPIO_PIN_S0S1, NRF_GPIO_PIN_NOSENSE);
    k_busy_wait(20);
}

static void check_pins(void) {
    struct {
        bool pu, pd, rise, high;
        uint32_t cnf, bridge;
    } r[NP] = {0};

    for (int i = 0; i < NP; i++) {
        uint32_t pin = pins[i].pin, n = pin;
        NRF_GPIO_Type *port = nrf_gpio_pin_port_decode(&n);

        k_sched_lock();
        uint32_t cnf = port->PIN_CNF[n];
        uint32_t out = nrf_gpio_pin_out_read(pin);

        r[i].pd = read_after(pin, NRF_GPIO_PIN_PULLDOWN);
        drive(pin, 0);
        r[i].rise = read_after(pin, NRF_GPIO_PIN_NOPULL); /* 1 = external pull-up */
        r[i].pu = read_after(pin, NRF_GPIO_PIN_PULLUP);
        r[i].cnf = port->PIN_CNF[n];
        /* 20 us at standard drive (a few mA): 0 means a real short to GND */
        drive(pin, 1);
        r[i].high = nrf_gpio_pin_read(pin);
        drive(pin, 0);
        for (int j = 0; j < NP; j++) {
            uint32_t m = pins[j].pin;
            if (j == i) {
                continue;
            }
            NRF_GPIO_Type *pj = nrf_gpio_pin_port_decode(&m);
            uint32_t cj = pj->PIN_CNF[m];
            bool alone, with;
            nrf_gpio_cfg_input(pin, NRF_GPIO_PIN_NOPULL);
            alone = read_after(pins[j].pin, NRF_GPIO_PIN_PULLUP);
            drive(pin, 0);
            with = nrf_gpio_pin_read(pins[j].pin);
            pj->PIN_CNF[m] = cj;
            if (alone && !with) {
                r[i].bridge |= BIT(j);
            }
        }
        nrf_gpio_pin_write(pin, out);
        port->PIN_CNF[n] = cnf;
        k_sched_unlock();
    }
    for (int i = 0; i < NP; i++) {
        LOG_INF("%s: pu=%d pd=%d rise=%d high=%d cnf=0x%x bridge=0x%04x %s", pins[i].name, r[i].pu,
                r[i].pd, r[i].rise, r[i].high, r[i].cnf, r[i].bridge,
                !r[i].high    ? "SHORT to GND"
                : !r[i].pu    ? "held low"
                : r[i].bridge ? "BRIDGED"
                : r[i].rise   ? "pulled up"
                              : "open");
        k_msleep(20);
    }
}

/* Voltage of the analog-capable pins, floating and with the internal pull-up
 * (about 13k): shows how strongly something outside pulls the pin down. */
static void log_leak(void) {
    static const struct {
        uint8_t idx, ain;
    } a[] = {{0, 0}, {1, 1}, {2, 4}, {3, 5}, {4, 2}, {5, 3}};
    const struct device *adc = DEVICE_DT_GET(DT_NODELABEL(adc));

    for (int i = 0; i < ARRAY_SIZE(a); i++) {
        uint32_t n = pins[a[i].idx].pin;
        NRF_GPIO_Type *port = nrf_gpio_pin_port_decode(&n);
        uint32_t cnf = port->PIN_CNF[n];
        int32_t mv[2] = {-1, -1};
        struct adc_channel_cfg ch = {
            .gain = ADC_GAIN_1_6,
            .reference = ADC_REF_INTERNAL,
            .acquisition_time = ADC_ACQ_TIME(ADC_ACQ_TIME_MICROSECONDS, 40),
            .channel_id = 0,
            .input_positive = SAADC_CH_PSELP_PSELP_AnalogInput0 + a[i].ain,
        };
        int err = adc_channel_setup(adc, &ch);

        for (int k = 0; k < 2 && err == 0; k++) {
            int16_t raw = 0;
            struct adc_sequence seq = {
                .channels = BIT(0), .buffer = &raw, .buffer_size = sizeof(raw), .resolution = 12};
            nrf_gpio_cfg_input(pins[a[i].idx].pin,
                               k ? NRF_GPIO_PIN_PULLUP : NRF_GPIO_PIN_NOPULL);
            k_msleep(2);
            err = adc_read(adc, &seq);
            mv[k] = (int32_t)raw * 3600 / 4096;
        }
        /* a pin left selected as ADC input reads 0 digitally */
        NRF_SAADC->CH[0].PSELP = SAADC_CH_PSELP_PSELP_NC;
        port->PIN_CNF[n] = cnf;
        LOG_INF("ADC %s: float=%d mV, int-pull-up=%d mV (err %d)", pins[a[i].idx].name, mv[0],
                mv[1], err);
        k_msleep(20);
    }
}

/* Key on each TCA9555 port, P00-P07 then P10-P17 (ASSIGN in pcb_v3_sch.py) */
static const char *const keys[16] = {"T0",  "T1",  "K07", "K02", "K03", "K04", "K01", "K00",
                                     "K06", "K05", "K08", "K09", "K10", "K12", "K11", "K13"};

/* Identity check: after power-up output = ffff, polarity = 0000, config = ffff.
 * The zeros cannot come from an idle (all high) bus. */
static bool ioex_present(void) {
    uint8_t r[8];
    int err[4];
    memset(r, 0xaa, sizeof(r));
    for (int i = 0; i < 4; i++) {
        err[i] = i2c_burst_read(bus, IOEX_ADDR, i * 2, &r[i * 2], 2);
    }
    if (err[0] || err[1] || err[2] || err[3]) {
        LOG_INF("TCA9555: no answer (err %d %d %d %d)", err[0], err[1], err[2], err[3]);
        return false;
    }
    LOG_INF("TCA9555 at 0x20: in=%02x%02x out=%02x%02x pol=%02x%02x cfg=%02x%02x INT=%d", r[0],
            r[1], r[2], r[3], r[4], r[5], r[6], r[7],
            gpio_pin_get_raw(ioex_int.port, ioex_int.pin));
    return true;
}

/* The output register is unused (all pins are inputs), so it can hold a marker:
 * if it reads ffff again, the chip has lost its supply in between. */
#define MARK 0xa5

static bool mark_ok(void) {
    uint8_t o[2] = {0};
    return i2c_burst_read(bus, IOEX_ADDR, 2, o, 2) == 0 && o[0] == MARK && o[1] == MARK;
}

/* Log every key change and every read failure for 3 s. */
static void watch_keys(uint16_t *last) {
    static uint32_t fail_since, fails;
    static bool marked;
    static const uint8_t mark[2] = {MARK, MARK};

    if (!marked) {
        marked = i2c_burst_write(bus, IOEX_ADDR, 2, mark, 2) == 0;
    }
    for (int i = 0; i < 150; i++) {
        uint8_t in[2];
        int irq = gpio_pin_get_raw(ioex_int.port, ioex_int.pin);
        int err = i2c_burst_read(bus, IOEX_ADDR, 0, in, 2);

        if (err) {
            if (fails++ == 0) {
                uint32_t acks = 0;
                fail_since = k_uptime_get_32();
                for (int x = 0; x < 8; x++) {
                    uint8_t v;
                    if (i2c_reg_read_byte(bus, IOEX_ADDR + x, 0, &v) == 0) {
                        acks |= BIT(x);
                    }
                }
                LOG_INF("FAIL start err=%d SDA=%u SCL=%u INT=%d, answers at 0x20+%02x", err,
                        (unsigned int)nrf_gpio_pin_read(NRF_GPIO_PIN_MAP(0, 4)),
                        (unsigned int)nrf_gpio_pin_read(NRF_GPIO_PIN_MAP(0, 5)), irq, acks);
            }
        } else {
            if (fails) {
                bool ok = mark_ok();
                LOG_INF("FAIL end: %u reads in %u ms, chip %s", fails,
                        k_uptime_get_32() - fail_since, ok ? "kept power" : "WAS RESET");
                fails = 0;
                if (!ok) {
                    i2c_burst_write(bus, IOEX_ADDR, 2, mark, 2);
                }
            }
            uint16_t now = in[0] | (in[1] << 8), diff = now ^ *last;
            for (int b = 0; b < 16; b++) {
                if (diff & BIT(b)) {
                    LOG_INF("KEY %s %s (P%d%d, INT was %s)", keys[b],
                            (now & BIT(b)) ? "up" : "DOWN", b / 8, b % 8, irq ? "high" : "LOW");
                }
            }
            *last = now;
        }
        k_msleep(20);
    }
}

static void bootloader_if_1200(void) {
    uint32_t baud = 0;
    if (uart_line_ctrl_get(console, UART_LINE_CTRL_BAUD_RATE, &baud) == 0 && baud == 1200) {
        NRF_POWER->GPREGRET = UF2_MAGIC;
        NVIC_SystemReset();
    }
}

static void scan_thread(void *a, void *b, void *c) {
    if (!device_is_ready(bus)) {
        LOG_ERR("I2C bus not ready");
        return;
    }
    LOG_INF("INT configure: %d", gpio_pin_configure_dt(&ioex_int, GPIO_INPUT));

    uint16_t key_state = 0xffff;

    while (true) {
        unsigned int found = 0;
        int last_err = 0;

        bootloader_if_1200();
        /* once seen, keep watching through failures */
        static bool seen;
        if (ioex_present() || seen) {
            seen = true;
            watch_keys(&key_state);
            continue;
        }
        for (int i = 0; i < 30; i++) {
            bootloader_if_1200();
            k_msleep(100);
        }
        LOG_INF("--- VDDH mode=%d REGOUT0=0x%x", (int)NRF_POWER->MAINREGSTATUS,
                NRF_UICR->REGOUT0);
        /* the stick driver owns the ADC and D1-D3 when it is enabled */
        if (!IS_ENABLED(CONFIG_LOW_POWER_ANALOG_INPUT)) {
            check_pins();
            log_leak();
        }
        for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
            uint8_t val;
            /* register read: nRF TWIM cannot do zero-length transfers */
            int err = i2c_reg_read_byte(bus, addr, 0x00, &val);
            if (err == 0) {
                LOG_INF("I2C device at 0x%02x", addr);
                found++;
            } else {
                last_err = err;
            }
        }
        LOG_INF("I2C scan: %u found (last err %d)", found, last_err);
    }
}

K_THREAD_DEFINE(myfish_scan_tid, 2048, scan_thread, NULL, NULL, NULL, 12, 0, 3000);
