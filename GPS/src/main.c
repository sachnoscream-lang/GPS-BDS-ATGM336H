#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"

/* ================== CẤU HÌNH UART CHO GPS ================== */
#define GPS_UART_NUM     UART_NUM_2
#define GPS_TX_PIN       17   // Nối vào chân RXD của module GPS
#define GPS_RX_PIN       16   // Nối vào chân TXD của module GPS
#define GPS_BAUD_RATE    9600          // Baudrate mặc định của ATGM336H
#define UART_BUF_SIZE    1024

static const char *TAG = "GPS_ATGM336H";

// Biến trạng thái toàn cục - để chương trình khác (vd BMI160) kiểm tra được
// xem GPS đã bắt tín hiệu vệ tinh hợp lệ chưa, không cần đọc log để biết.
volatile bool gps_has_fix = false;
volatile float gps_speed_kmh = 0.0f;
volatile float gps_latitude = 0.0f;
volatile float gps_longitude = 0.0f;

/* ================== KIỂM TRA CHECKSUM NMEA ================== */
// Mỗi dòng NMEA có dạng: $...,...,...*XX  (XX là mã checksum 2 ký tự hex)
// Checksum = phép XOR toàn bộ ký tự nằm giữa dấu '$' và dấu '*'.
// Nếu dữ liệu bị lỗi/nhiễu trong lúc truyền, checksum tính lại sẽ KHÔNG khớp
// với checksum module gửi kèm -> phát hiện và loại bỏ dòng dữ liệu sai.
static bool nmea_checksum_valid(const char *line)
{
    if (line[0] != '$') return false;

    const char *star = strchr(line, '*');
    if (star == NULL) return false; // Không có checksum kèm theo -> coi là không hợp lệ

    uint8_t calculated = 0;
    for (const char *p = line + 1; p < star; p++) {
        calculated ^= (uint8_t)(*p);
    }

    uint8_t received = (uint8_t)strtol(star + 1, NULL, 16); // Đổi 2 ký tự hex sau dấu * thành số
    return calculated == received;
}

/* ================== KHỞI TẠO UART ================== */
static void gps_uart_init(void)
{
    uart_config_t uart_config = {
        .baud_rate = GPS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(GPS_UART_NUM, UART_BUF_SIZE, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(GPS_UART_NUM, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(GPS_UART_NUM, GPS_TX_PIN, GPS_RX_PIN,
                                   UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_LOGI(TAG, "Da khoi tao UART cho GPS thanh cong!");
}

/* ================== PHÂN TÍCH CÂU LỆNH $GxRMC (Vị trí + Tốc độ) ================== */
// Ví dụ format: $GNRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A
//                      giờ    trạng thái  vĩ độ         kinh độ      tốc độ(knots) hướng
static void parse_rmc(char *line)
{
    // BƯỚC 1: Kiểm tra checksum trước tiên - loại bỏ ngay nếu dữ liệu bị lỗi
    if (!nmea_checksum_valid(line)) {
        ESP_LOGW(TAG, "Checksum SAI - bo qua dong du lieu loi: %s", line);
        return;
    }

    // BƯỚC 2: Kiểm tra đúng loại câu lệnh RMC (có thể là $GPRMC, $GNRMC, $BDRMC...)
    if (strstr(line, "RMC") == NULL) return;

    char *token;
    char *rest = line;
    int field = 0;
    char status = 'V';       // A = có tín hiệu hợp lệ, V = chưa có tín hiệu
    float lat = 0, lon = 0, speed_knots = 0, heading = 0;
    char lat_dir = 'N', lon_dir = 'E';
    bool parse_error = false;

    while ((token = strsep(&rest, ",")) != NULL) {
        switch (field) {
            case 2:
                if (strlen(token) == 0) { parse_error = true; break; }
                status = token[0];
                break;
            case 3: lat = atof(token); break;
            case 4: lat_dir = (strlen(token) > 0) ? token[0] : 'N'; break;
            case 5: lon = atof(token); break;
            case 6: lon_dir = (strlen(token) > 0) ? token[0] : 'E'; break;
            case 7: speed_knots = atof(token); break;
            case 8: heading = atof(token); break;
        }
        field++;
    }

    // BƯỚC 3: Kiểm tra đủ số trường dữ liệu (dòng bị cắt giữa chừng sẽ thiếu trường)
    if (field < 9 || parse_error) {
        ESP_LOGW(TAG, "Du lieu bi thieu truong (co the bi cat giua chung) - bo qua");
        return;
    }

    if (status != 'A') {
        gps_has_fix = false;
        ESP_LOGW(TAG, "Chua bat duoc tin hieu GPS hop le (dang do satellite...)");
        return;
    }

    // Quy đổi định dạng ddmm.mmmm sang độ thập phân (decimal degrees)
    int lat_deg = (int)(lat / 100);
    float lat_min = lat - (lat_deg * 100);
    float lat_decimal = lat_deg + (lat_min / 60.0f);
    if (lat_dir == 'S') lat_decimal = -lat_decimal;

    int lon_deg = (int)(lon / 100);
    float lon_min = lon - (lon_deg * 100);
    float lon_decimal = lon_deg + (lon_min / 60.0f);
    if (lon_dir == 'W') lon_decimal = -lon_decimal;

    // Quy đổi tốc độ từ knots (hải lý/giờ) sang km/h (1 knot = 1.852 km/h)
    float speed_kmh = speed_knots * 1.852f;

    // Cập nhật biến toàn cục - để code khác đọc được ngay, không cần qua log
    gps_has_fix = true;
    gps_speed_kmh = speed_kmh;
    gps_latitude = lat_decimal;
    gps_longitude = lon_decimal;

    printf("===== GPS DATA =====\r\n");
    printf("Vi do       : %.6f\r\n", lat_decimal);
    printf("Kinh do     : %.6f\r\n", lon_decimal);
    printf("Toc do      : %.2f km/h\r\n", speed_kmh);
    printf("Huong di    : %.1f do\r\n", heading);
    printf("=====================\r\n\r\n");
}

/* ================== TASK ĐỌC DỮ LIỆU GPS LIÊN TỤC ================== */
static void gps_read_task(void *pvParameters)
{
    uint8_t data[UART_BUF_SIZE];
    char line_buffer[256];
    int line_pos = 0;

    while (1) {
        int len = uart_read_bytes(GPS_UART_NUM, data, UART_BUF_SIZE - 1, pdMS_TO_TICKS(100));
        if (len > 0) {
            for (int i = 0; i < len; i++) {
                char c = (char)data[i];
                if (c == '\n') {
                    line_buffer[line_pos] = '\0';
                    parse_rmc(line_buffer);   // Xử lý dòng NMEA vừa nhận đủ
                    line_pos = 0;
                } else if (c != '\r' && line_pos < sizeof(line_buffer) - 1) {
                    line_buffer[line_pos++] = c;
                }
            }
        }
    }
}

/* ================== HÀM CHÍNH ================== */
void app_main(void)
{
    gps_uart_init();
    xTaskCreate(gps_read_task, "gps_read_task", 4096, NULL, 5, NULL);

    // Ví dụ: 1 task khác (giả lập) kiểm tra trạng thái GPS mà KHÔNG cần đọc log,
    // chỉ cần đọc trực tiếp biến toàn cục gps_has_fix / gps_speed_kmh
    while (1) {
        if (gps_has_fix) {
            ESP_LOGI(TAG, "[Kiem tra tu ben ngoai] GPS OK - Toc do hien tai: %.2f km/h", gps_speed_kmh);
        } else {
            ESP_LOGI(TAG, "[Kiem tra tu ben ngoai] GPS chua co tin hieu hop le.");
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}