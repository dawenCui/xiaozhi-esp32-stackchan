/*
 * SCSerial.cpp
 * FIT serial servo hardware interface layer program
 */

#include "SCSerial.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "SCSerial";

SCSerial::SCSerial()
{
    IOTimeOut = 100;
    uart_num  = UART_NUM_MAX;
}

SCSerial::SCSerial(u8 End) : SCS(End)
{
    IOTimeOut = 100;
    uart_num  = UART_NUM_MAX;
}

SCSerial::SCSerial(u8 End, u8 Level) : SCS(End, Level)
{
    IOTimeOut = 100;
    uart_num  = UART_NUM_MAX;
}

bool SCSerial::begin(uart_port_t uart_num, int baud_rate, int tx_pin, int rx_pin, int buf_size)
{
    this->uart_num = uart_num;

    uart_config_t uart_config = {
        .baud_rate           = baud_rate,
        .data_bits           = UART_DATA_8_BITS,
        .parity              = UART_PARITY_DISABLE,
        .stop_bits           = UART_STOP_BITS_1,
        .flow_ctrl           = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk          = UART_SCLK_APB,
    };

    esp_err_t ret = uart_driver_install(uart_num, buf_size, buf_size, 0, NULL, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to install UART driver: %s", esp_err_to_name(ret));
        this->uart_num = UART_NUM_MAX;
        return false;
    }

    ret = uart_param_config(uart_num, &uart_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure UART: %s", esp_err_to_name(ret));
        uart_driver_delete(uart_num);
        this->uart_num = UART_NUM_MAX;
        return false;
    }

    ret = uart_set_pin(uart_num, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set UART pins: %s", esp_err_to_name(ret));
        uart_driver_delete(uart_num);
        this->uart_num = UART_NUM_MAX;
        return false;
    }

    return true;
}

void SCSerial::end()
{
    if (uart_num < UART_NUM_MAX) {
        uart_driver_delete(uart_num);
        uart_num = UART_NUM_MAX;
    }
}

int SCSerial::readSCS(unsigned char *nDat, int nLen)
{
    if (uart_num >= UART_NUM_MAX) {
        return 0;
    }

    int Size        = 0;
    int64_t t_begin = esp_timer_get_time() / 1000;  // Convert to milliseconds

    // Batch-read whatever the driver already buffered. One byte per poll spins
    // for as long as configTICK_RATE_HZ makes pdMS_TO_TICKS(1) round to zero
    // ticks (it does at 100 Hz), which starves equal-priority tasks.
    while (Size < nLen) {
        size_t available = 0;
        uart_get_buffered_data_len(uart_num, &available);

        if (available > 0) {
            unsigned char scratch[16];
            int want = (int)available;
            if (want > nLen - Size) {
                want = nLen - Size;
            }
            unsigned char* dst;
            if (nDat) {
                dst = nDat + Size;
            } else {
                if (want > (int)sizeof(scratch)) {
                    want = (int)sizeof(scratch);
                }
                dst = scratch;
            }
            int len = uart_read_bytes(uart_num, dst, want, 0);
            if (len > 0) {
                Size += len;
                t_begin = esp_timer_get_time() / 1000;
                continue;
            }
        }

        if ((esp_timer_get_time() / 1000) - t_begin > static_cast<int64_t>(IOTimeOut)) {
            break;
        }

        vTaskDelay(1);
    }

    return Size;
}

int SCSerial::writeSCS(unsigned char *nDat, int nLen)
{
    if (uart_num >= UART_NUM_MAX || nDat == NULL) {
        ESP_LOGW(TAG, "writeSCS invalid: uart_num=%d nDat=%p", (int)uart_num, nDat);
        return 0;
    }

    int len = uart_write_bytes(uart_num, (const char *)nDat, nLen);
    if (len != nLen) {
        ESP_LOGW(TAG, "uart_write_bytes want=%d got=%d", nLen, len);
    }
    return len;
}

int SCSerial::writeSCS(unsigned char bDat)
{
    if (uart_num >= UART_NUM_MAX) {
        return 0;
    }

    int len = uart_write_bytes(uart_num, (const char *)&bDat, 1);
    return len;
}

void SCSerial::rFlushSCS()
{
    if (uart_num >= UART_NUM_MAX) {
        return;
    }

    uart_flush_input(uart_num);
}

void SCSerial::wFlushSCS()
{
    if (uart_num >= UART_NUM_MAX) {
        return;
    }

    uart_wait_tx_done(uart_num, pdMS_TO_TICKS(100));
}