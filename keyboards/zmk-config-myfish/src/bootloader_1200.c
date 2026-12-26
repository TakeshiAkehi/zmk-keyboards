/* Test firmware only: opening the log port at 1200 baud reboots into the UF2
 * bootloader, so that the next firmware can be written without the button.
 * SPDX-License-Identifier: MIT */
#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <hal/nrf_power.h>

#define UF2_MAGIC 0x57 /* GPREGRET value of the Adafruit nRF52 bootloader */

static const struct device *const console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

static void check(struct k_work *work) {
    uint32_t baud = 0;

    if (uart_line_ctrl_get(console, UART_LINE_CTRL_BAUD_RATE, &baud) == 0 && baud == 1200) {
        NRF_POWER->GPREGRET = UF2_MAGIC;
        NVIC_SystemReset();
    }
    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(200));
}

static K_WORK_DELAYABLE_DEFINE(check_work, check);

static int start(void) {
    k_work_schedule(&check_work, K_SECONDS(3));
    return 0;
}
SYS_INIT(start, APPLICATION, 99);
