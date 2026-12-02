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
#define WEATHER_SERVER "wttr.in"
#define WEATHER_PORT "80"
#define WEB_PATH   "/location"
#define POST_PATH  "/data"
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

/* Returns pointer to the body of an HTTP response, or NULL if no header terminator */
static const char *http_body(const char *resp)
{
    const char *b = strstr(resp, "\r\n\r\n");
    return b ? b + 4 : NULL;
}

/* Copy everything before the first comma, replacing spaces with '+' for the URL */
static void city_from_location(const char *loc, char *city, size_t size)
{
    size_t i = 0; 
    for (; loc[i] != '\0' && loc[i] != ',' && i < size - 1; i++)        // iterate until comma or end of string reached
    {
        city[i] = (loc[i] == ' ') ? '+' : loc[i]; 
    }
    city[i] = '\0';                 // terminate string 
}

static int http_request(const char *req, size_t req_len, char *out, size_t out_size, 
        const char *server, const char *port)
{
    const struct addrinfo hints = 
    {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res;

    int err = getaddrinfo(server, port, &hints, &res);
    if(err != 0 || res == NULL) 
    {
        ESP_LOGE(TAG, "DNS lookup failed err=%d res=%p", err, res);
        return -1;
    }

    int s = socket(res->ai_family, res->ai_socktype, 0);
    if(s < 0) 
    {
        ESP_LOGE(TAG, "... Failed to allocate socket.");
        freeaddrinfo(res);
        return -1;
    }    

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if(connect(s, res->ai_addr, res->ai_addrlen) != 0) 
    {
        ESP_LOGE(TAG, "... socket connect failed errno=%d", errno);
        close(s);
        freeaddrinfo(res);
        return -1; 
    }
    freeaddrinfo(res);

    if (write(s, req, req_len) < 0)
    {
        ESP_LOGE(TAG, "... socket send failed");
        close(s); 
        return -1;
    }

    int total = 0, r; 
    while (total < (int)out_size - 1 &&
            (r = read(s, out + total, out_size - 1 - total)) > 0)
    {
        total += r; 
    }
    out[total] = '\0';
    close(s);
    return total; 
}

static void http_get_task(void *pvParameters)
{
    char resp[512];
    char request[320];
    char body[200];
    char location[150];
    char city[64];
    char cityTemp[35];

    while(1) {
        // -------- get temperature --------
        float temp, tempF;                          // create floats to hold temp

        esp_err_t ret = shtc3_cmd(0x3517);          // wakeup command 0x3517
        if (ret != ESP_OK) { ESP_LOGE(TAG, "wakeup: %s", esp_err_to_name(ret)); continue; }     // skip loop if error detected
        vTaskDelay(pdMS_TO_TICKS(10));              // wait before next commands 

        tempF = 0; 

        if (shtc3ReadTemp(&temp) == ESP_OK)         // check temp read is fine
        {
            tempF = temp * 9 / 5 + 32;
            ESP_LOGI(TAG, "Temperature: %.f C (%.f F)", temp, tempF);
        }

        ret = shtc3_cmd(0xB098);                    // back to sleep 
        if (ret != ESP_OK) { ESP_LOGE(TAG, "read: %s", esp_err_to_name(ret)); continue; }       // skip loop if error detected

        
        // --------  GET /location  --------
        int n = http_request(REQUEST, strlen(REQUEST), resp, sizeof(resp), WEB_SERVER, WEB_PORT); 

        const char *b = (n > 0) ? http_body(resp) : NULL; 
        if (!b)
        {
            ESP_LOGE(TAG, "Location request failed");
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        snprintf(location, sizeof(location), "%s", b);
        ESP_LOGI(TAG, "Server location: %s", location);


        // -------- get wttr.io temp --------

        // isolate the city part of the location 
        city_from_location(location, city, sizeof(city)); 
        ESP_LOGI(TAG, "City: %s", city);

        int len = snprintf(request, sizeof(request),
            "GET /%s?format=%%t HTTP/1.0\r\n"           // %%t -> literal %t for wttr.in
            "Host: " WEATHER_SERVER "\r\n"
            "User-Agent: curl/7.68.0\r\n"
            "\r\n", city);

        snprintf(cityTemp, sizeof(cityTemp), "n/a");    // if lookup fails 
        if (len > 0 && len < (int)sizeof(request))
        {
            n = http_request(request, len, resp, sizeof(resp),
                    WEATHER_SERVER, WEATHER_PORT);
            b = (n > 0) ? http_body(resp) : NULL;
            if (b)
            {
                snprintf(cityTemp, sizeof(cityTemp), "%s", b);
                cityTemp[strcspn(cityTemp, "\r\n")] = '\0';         // trim trailing newline
                ESP_LOGI(TAG, "City temp: %s", cityTemp);
            }
            else 
            {
                ESP_LOGE(TAG, "wttr.in request failed");
            }
        }

        
        // --------  POST temperature  --------
        snprintf(body, sizeof(body), "ESP32C3 temperature: %.1f°F | city temperature: %s %s}", tempF, city, cityTemp);

        len = snprintf(request, sizeof(request),
            "POST " POST_PATH " HTTP/1.0\r\n"
            "Host: " WEB_SERVER ":" WEB_PORT "\r\n"
            "User-Agent: esp-idf/1.0 esp32\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: %d\r\n"
            "\r\n"
            "%s",
            (int)strlen(body), body);
        
        if (len > 0 || len < (int)sizeof(request))
        {
            n = http_request(request, len, resp, sizeof(resp), WEB_SERVER, WEB_PORT);
            if (n > 0) ESP_LOGI(TAG, "POST done, got %d bytes back", n);
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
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

    xTaskCreate(&http_get_task, "http_get_task", 8192, NULL, 5, NULL);
}
