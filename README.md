# GPS-BDS-ATGM336H
app_main()
    │
    ├─→ Khởi tạo UART (gps_uart_init)
    │
    ├─→ Tạo 1 Task riêng chạy song song: gps_read_task
    │        (Task này chạy liên tục, độc lập, đọc dữ liệu GPS 24/7)
    │
    └─→ Vòng lặp chính (while(1)): mỗi 2 giây in ra trạng thái GPS hiện tại
    CHI TIẾT TỪNG BƯỚC
Bước 1: gps_uart_init() — Mở giao tiếp với module GPS
uart_driver_install(...)
uart_param_config(...)
uart_set_pin(...)

Cấu hình UART2 của ESP32 với tốc độ 9600 baud (đúng tốc độ mặc định module ATGM336H đang xuất ra).
Gán đúng 2 chân vật lý: GPIO16 (nhận dữ liệu từ GPS) và GPIO17 (gửi lệnh tới GPS, dù trong code này chưa dùng để gửi gì).

Bước 2: Tạo Task riêng để đọc GPS liên tục
xTaskCreate(gps_read_task, "gps_read_task", 4096, NULL, 5, NULL);

FreeRTOS cho phép chạy nhiều tác vụ song song — đây là lý do tạo hẳn 1 Task riêng cho việc đọc GPS, thay vì nhét vào app_main. Việc đọc GPS diễn ra độc lập, không chặn các phần code khác (nếu sau này bạn tích hợp thêm BMI160, âm thanh... vào cùng project, chúng vẫn chạy song song bình thường).

Bước 3: Bên trong gps_read_task — Vòng lặp đọc dữ liệu vô tận
while (1) {
    int len = uart_read_bytes(...);  // Đọc dữ liệu thô từ UART

Cứ mỗi 100ms, hàm này kiểm tra xem có dữ liệu mới nào từ module GPS gửi về không.

Module GPS thực tế gửi dữ liệu như thế nào? Nó liên tục "phun" ra hàng loạt dòng text (mỗi giây 1 lần theo mặc định), ví dụ:
$GNRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4...*6A
$GNGGA,123519,4807.038,N,01131.000,E,1,08,0.9...*47
$GPGSV,3,1,11,10,63,137,17...*74
...
Rất nhiều dòng khác nhau, không phải tất cả đều cần dùng.
Bước 4: Ghép từng ký tự thành 1 dòng hoàn chỉnh
for (int i = 0; i < len; i++) {
    char c = (char)data[i];
    if (c == '\n') {
        line_buffer[line_pos] = '\0';
        parse_rmc(line_buffer);
        line_pos = 0;
    } else if (c != '\r' ...) {
        line_buffer[line_pos++] = c;
    }
}

UART gửi về từng byte một, không phải cả dòng liền lúc. Đoạn code này giống như đang "ghép từng chữ cái" cho tới khi gặp ký tự xuống dòng (\n) — lúc đó mới coi là 1 dòng NMEA hoàn chỉnh, đem đi xử lý.
Ký tự \r (carriage return) bị bỏ qua vì không cần thiết.

Bước 5: parse_rmc() — "Bộ lọc thông minh" xử lý từng dòng
Đây là trái tim của toàn bộ code, xử lý theo 3 lớp kiểm tra tuần tự:
Lớp kiểm tra 1 — Checksum:
if (!nmea_checksum_valid(line)) {
    return; // Dữ liệu lỗi -> vứt bỏ ngay, không xử lý tiếp
}
Tính toán lại mã kiểm tra (checksum), so sánh với mã module gửi kèm — nếu không khớp nghĩa là dữ liệu bị nhiễu trong lúc truyền, loại bỏ ngay lập tức.
Lớp kiểm tra 2 — Đúng loại câu lệnh:
if (strstr(line, "RMC") == NULL) return;
Vì module gửi về nhiều loại dòng khác nhau (RMC, GGA, GSV...), code này chỉ quan tâm dòng RMC (vì nó chứa cả vị trí LẪN tốc độ trong 1 dòng duy nhất, tiện lợi nhất) — các dòng khác bị bỏ qua ngay.
Lớp kiểm tra 3 — Tách dữ liệu (parsing):
while ((token = strsep(&rest, ",")) != NULL) {
    switch (field) {
        case 3: lat = atof(token); break;
        ...
    }
    field++;
}
Dòng NMEA có dạng $GNRMC,gio,trangthai,vido,huongvido,kinhdo,..., các trường cách nhau bằng dấu phẩy. Đoạn này cắt chuỗi theo dấu phẩy, đếm từng trường theo đúng vị trí quy định trong chuẩn NMEA để lấy đúng giá trị cần (vĩ độ ở vị trí thứ 3, kinh độ vị trí thứ 5, tốc độ vị trí thứ 7...).
Kiểm tra đủ trường:
if (field < 9 || parse_error) return;
Nếu dòng bị cắt cụt giữa chừng (do lỗi truyền dữ liệu), số trường đếm được sẽ ít hơn 9 → phát hiện và loại bỏ, tránh dùng dữ liệu thiếu.
Bước 6: Kiểm tra đã có tín hiệu vệ tinh thật sự chưa
if (status != 'A') {
    gps_has_fix = false;
    return;
}

status = 'A' nghĩa là module đã khóa được tín hiệu vệ tinh hợp lệ (Active).
status = 'V' nghĩa là chưa bắt được tín hiệu (Void) — thường xảy ra lúc mới bật máy, hoặc đang ở trong nhà không thấy bầu trời.

Bước 7: Quy đổi đơn vị — biến số thô thành số dễ hiểu
int lat_deg = (int)(lat / 100);
float lat_min = lat - (lat_deg * 100);
float lat_decimal = lat_deg + (lat_min / 60.0f);

Module gửi vĩ độ theo định dạng lạ: ddmm.mmmm (độ ghép liền với phút) — ví dụ 4807.038 nghĩa là 48 độ, 07.038 phút, không phải "48.07038 độ" như bạn tưởng.
Đoạn code này tách riêng phần độ và phần phút, rồi quy đổi đúng công thức toán học sang độ thập phân chuẩn (decimal degrees) — định dạng quen thuộc dùng trên Google Maps.

float speed_kmh = speed_knots * 1.852f;

Module đo tốc độ theo đơn vị knots (hải lý/giờ) — nhân với 1.852 để đổi sang km/h quen thuộc hơn.

Bước 8: Lưu kết quả vào biến toàn cục + in ra màn hình
gps_has_fix = true;
gps_speed_kmh = speed_kmh;
gps_latitude = lat_decimal;
gps_longitude = lon_decimal;

printf("===== GPS DATA =====\r\n"...);

Ghi kết quả vào biến toàn cục — để bất kỳ phần code nào khác trong project (kể cả task khác) đều đọc được ngay, không cần parse lại từ đầu.
Đồng thời in ra Serial để bạn theo dõi trực tiếp qua idf.py monitor.

Bước 9: Vòng lặp trong app_main — Minh họa cách "dùng" dữ liệu GPS
while (1) {
    if (gps_has_fix) {
        ESP_LOGI(TAG, "GPS OK - Toc do: %.2f km/h", gps_speed_kmh);
    } else {
        ESP_LOGI(TAG, "GPS chua co tin hieu");
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
}
Đây là ví dụ mô phỏng: 1 phần code khác (giả sử sau này là logic điều khiển động cơ/âm thanh) chỉ cần đọc thẳng biến gps_has_fix và gps_speed_kmh, không cần biết gì về UART hay NMEA phía sau — thể hiện đúng nguyên tắc "tách lớp" (đọc dữ liệu và dùng dữ liệu là 2 việc độc lập).
TÓM TẮT BẰNG 1 CÂU

Module GPS liên tục "phun" hàng loạt dòng text qua dây UART → ESP32 ghép từng byte thành từng dòng hoàn chỉnh → lọc bỏ dòng lỗi (checksum sai, thiếu trường) → chỉ giữ lại dòng RMC → tách lấy vĩ độ/kinh độ/tốc độ → quy đổi sang đơn vị dễ hiểu → lưu vào biến toàn cục để các phần code khác dùng lại ngay lập tức.
