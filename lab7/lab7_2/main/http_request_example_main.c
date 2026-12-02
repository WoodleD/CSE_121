/* HTTP GET Example using plain POSIX sockets

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "protocol_examples_common.h"
#include "driver/i2c_master.h"

#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/netdb.h"
#include "lwip/dns.h"
#include "sdkconfig.h"

/* Constants that aren't configurable in menuconfig */
#define WEB_SERVER "172.20.10.3"
#define WEB_PORT   "1234"
#define WEB_PATH   "/"
#define SDA_IO     7
#define SCL_IO     8
#define SHTC3_ADDR 0x70

static i2c_master_dev_handle_t dev;
static const char *TAG = "WeatherPoster";

static const char *REQUEST = "GET " WEB_PATH " HTTP/1.0\r\n"
    "Host: "WEB_SERVER":"WEB_PORT"\r\n"
    "User-Agent: esp-idf/1.0 esp32\r\n"
    "\r\n";

/*
* Purpose:      Split 16 bit commands into a high byte and a low byte, 
*               then send command 
*
* Parameters:   cmd:    Command to be sent 
*
* Returns:      esp_err_t 
*/
static esp_err_t shtc3_cmd(uint16_t cmd)
{
    uint8_t buf[2] = { cmd >> 8, cmd & 0xFF };      // make 2 byte buffer of the MSB and LSB 
    return i2c_master_transmit(dev, buf, 2, 1000);  // transmit the buffer, return error code
}

/*
* Purpose:      Use the checksum byte of the SHTC3 output to check 
*               read results, according to the calculation specified by
*               the SHTC3 datasheet 
*
* Parameters:   *data:  data that will be checked 
*               len:    how many bytes to check from data (likely 2)
*
* Returns:      8-bit crc value that can be used to check reading 
*/
static uint8_t checkSum(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;                         // crc is initialized to all 1's 
    for (size_t i = 0; i < len; i++)            // iterate through bytes 
    {
        crc ^= data[i];                         // XOR crc with ith byte
        for (int j = 0; j < 8; j++)             // iterate through all 8 bits of the byte
        {
            if (crc & 0x80)                     // if crc's first most significant bit is 1
            {
                crc = (crc << 1) ^ 0x31;        // bitshift it left one, and XOR it with 0x31
            }
            else                                // if first bit isn't 1
            {
                crc <<= 1;                      // just shift left 
            }
        }
    }
    return crc; 
}

/*
* Purpose:      Read temperature from SHTC3 sensor, store in address
*               passed by caller
*
* Parameters:   *t:     Pointer to a float that temp will be stored in 
*
* Returns:      esp_err_t 
*/
static esp_err_t shtc3ReadTemp(float *t)
{
    uint8_t d[3];                                   // this is where we will store the 6 byte measurement

    esp_err_t ret = shtc3_cmd(0x7866);              // Read T first, normal mode, no clock stretching
    if (ret != ESP_OK) { ESP_LOGE(TAG, "measure: %s", esp_err_to_name(ret)); shtc3_cmd(0xB098); return ret; }
    vTaskDelay(pdMS_TO_TICKS(20));                  // REALLY IMPORTANT max measurement time is ~12 ms 
   
    ret = i2c_master_receive(dev, d, 3, 1000);      // read 3 bytes from SHTC3 into d array, 1000 Hz
    
    if (checkSum(&d[0], 2) != d[2])                 // if our checksum result doesn't match d[2]
    {
        ESP_LOGE(TAG, "Temp CRC mismatch detected");// print that there's been a mismatch
        return ESP_ERR_INVALID_CRC;                 // exit with error
    }

    uint16_t raw_t  = (d[0] << 8) | d[1];           // bit shift MSB to the left side of 16 bits, concatenate LSB on right side
    *t = -45.0f + 175.0f * raw_t / 65536.0f;        // Temp conversion formula from SHTC Datasheet
    return ESP_OK;                                  // if we made it this far, everything worked and we can send ESP_OK
}

static void http_get_task(void *pvParameters)
{
    const struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res;
    struct in_addr *addr;
    int s, r;
    char recv_buf[64];

    while(1) {
        float temp, tempF;                          // create floats to hold temp

        esp_err_t ret = shtc3_cmd(0x3517);          // wakeup command 0x3517
        if (ret != ESP_OK) { ESP_LOGE(TAG, "wakeup: %s", esp_err_to_name(ret)); continue; }     // skip loop if error detected
        vTaskDelay(pdMS_TO_TICKS(10));              // wait before next commands 

        tempF = temp * 9 / 5 + 32;

        if (shtc3ReadTemp(&temp) == ESP_OK)         // check temp read is fine
            ESP_LOGI(TAG, "Temperature: %.f C (%.f F)", temp, tempF);

        ret = shtc3_cmd(0xB098);                    // back to sleep 
        if (ret != ESP_OK) { ESP_LOGE(TAG, "read: %s", esp_err_to_name(ret)); continue; }       // skip loop if error detected

        int err = getaddrinfo(WEB_SERVER, WEB_PORT, &hints, &res);

        if(err != 0 || res == NULL) {
            ESP_LOGE(TAG, "DNS lookup failed err=%d res=%p", err, res);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }

        /* Code to print the resolved IP.

           Note: inet_ntoa is non-reentrant, look at ipaddr_ntoa_r for "real" code */
        addr = &((struct sockaddr_in *)res->ai_addr)->sin_addr;
        ESP_LOGI(TAG, "DNS lookup succeeded. IP=%s", inet_ntoa(*addr));

        s = socket(res->ai_family, res->ai_socktype, 0);
        if(s < 0) {
            ESP_LOGE(TAG, "... Failed to allocate socket.");
            freeaddrinfo(res);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }
        ESP_LOGI(TAG, "... allocated socket");

        if(connect(s, res->ai_addr, res->ai_addrlen) != 0) {
            ESP_LOGE(TAG, "... socket connect failed errno=%d", errno);
            close(s);
            freeaddrinfo(res);
            vTaskDelay(4000 / portTICK_PERIOD_MS);
            continue;
        }

        ESP_LOGI(TAG, "... connected");
        freeaddrinfo(res);

        
        const char *message = "{ device : ESP32C3 , temp: ";
        char body[100]; 
        snprintf(body, sizeof(body), "%s%.1f%s", message, temp, "C}");
        char request[256];

        int len = snprintf(request, sizeof(request),
            "POST " WEB_PATH " HTTP/1.0\r\n"
            "Host: " WEB_SERVER ":" WEB_PORT "\r\n"
            "User-Agent: esp-idf/1.0 esp32\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: %d\r\n"
            "\r\n"
            "%s",
            (int)strlen(body), body);
        
        if (len < 0 || len >= (int)sizeof(request))
        {
            ESP_LOGE(TAG, "Request buffer too small");
            close(s);
            continue; 
        }

        if (write(s, request, len) < 0)
        {
            ESP_LOGE(TAG, "... socket send failed");
            close(s); 
            vTaskDelay(4000 / portTICK_PERIOD_MS);
            continue; 
        }

        ESP_LOGI(TAG, "... socket send success");

        struct timeval receiving_timeout;
        receiving_timeout.tv_sec = 5;
        receiving_timeout.tv_usec = 0;
        if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &receiving_timeout,
                sizeof(receiving_timeout)) < 0) {
            ESP_LOGE(TAG, "... failed to set socket receiving timeout");
            close(s);
            vTaskDelay(4000 / portTICK_PERIOD_MS);
            continue;
        }
        ESP_LOGI(TAG, "... set socket receiving timeout success");

        /* Read HTTP response */
        do {
            bzero(recv_buf, sizeof(recv_buf));
            r = read(s, recv_buf, sizeof(recv_buf)-1);
            for(int i = 0; i < r; i++) {
                putchar(recv_buf[i]);
            }
        } while(r > 0);

        ESP_LOGI(TAG, "... done reading from socket. Last read return=%d errno=%d.", r, errno);
        close(s);
        for(int countdown = 10; countdown >= 0; countdown--) {
            ESP_LOGI(TAG, "%d... ", countdown);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
        ESP_LOGI(TAG, "Starting again!");
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK( nvs_flash_init() );
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    i2c_master_bus_config_t bus_cfg = {             // describe the bus 
        .i2c_port = I2C_NUM_0,                      // esp32c3 only has one I2C controller
        .sda_io_num = SDA_IO,                       // SDA pin 7 
        .scl_io_num = SCL_IO,                       // SCL pin 8 
        .clk_source = I2C_CLK_SRC_DEFAULT,          // default clock which feeds the SHTC3
        .glitch_ignore_cnt = 7,                     // this ignores short noise spikes on the lines
        .flags.enable_internal_pullup = true,       // turn on the weak pull ups 
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));        // create bus, store in bus handle 

    // print our ESP_ERR to see if anything malfunctions 
    ESP_LOGI(TAG, "probe 0x70: %s", esp_err_to_name(i2c_master_probe(bus, SHTC3_ADDR, 100)));

    i2c_device_config_t dev_cfg = {                 // register the device 
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SHTC3_ADDR,               // input the address (0x70) of the SHTC3
        .scl_speed_hz = 100000,                     // speed is 100 kHz
    };

    // register the SHTC3 on the bus
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_cfg, &dev));

    /* This helper function configures Wi-Fi or Ethernet, as selected in menuconfig.
     * Read "Establishing Wi-Fi or Ethernet Connection" section in
     * examples/protocols/README.md for more information about this function.
     */
    ESP_ERROR_CHECK(example_connect());

    xTaskCreate(&http_get_task, "http_get_task", 4096, NULL, 5, NULL);
}
