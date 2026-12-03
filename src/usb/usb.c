#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/usb/usb_device.h>

#include "colibri/usb.h"

int usb_initialize()
{
    int error = usb_enable(NULL);
    if (error != 0) {
        printk("Failed to enable USB stack: %d\n", error);
        return error;
    }

    const struct device* usb_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_uart_mcumgr));
    if (!device_is_ready(usb_dev)) {
        printk("USB CDC ACM device not ready\n");
        return -ENODEV;
    }

    /*
     * Without flow control, the CDC ACM driver's poll_out() discards bytes
     * when its TX ring buffer is full, which truncates large MCUmgr responses
     * (file downloads). With it, poll_out() waits for room instead. USB CDC
     * has no RTS/CTS lines: this only switches the driver's behaviour, and
     * replaces the board-level `hw-flow-control` devicetree property.
     */
    struct uart_config cfg;
    error = uart_config_get(usb_dev, &cfg);
    if (error == 0) {
        cfg.flow_ctrl = UART_CFG_FLOW_CTRL_RTS_CTS;
        error = uart_configure(usb_dev, &cfg);
    }
    if (error != 0) {
        printk("USB CDC ACM: cannot enable flow control: %d\n", error);
    }

    printk("USB enabled. MCUmgr is available over CDC ACM.\n");
    return 0;
}
