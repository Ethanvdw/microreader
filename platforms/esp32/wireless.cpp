#ifndef QEMU_BUILD
#include "wireless.h"

#include <atomic>
#include <cstring>
#include <dirent.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "esp_wifi.h"
#include "microreader/RecoverableFile.h"
#include "microreader/content/Book.h"
#include "microreader/content/Transfer.h"
#include "nvs_flash.h"
#include "qrcodegen.h"

namespace {
using namespace microreader;
constexpr char index_file[] = "/sdcard/.microreader/book_index.dat";
constexpr char partial[] = "/sdcard/.microreader/wireless.part";
constexpr char address[] = "http://192.168.4.1";
constexpr unsigned char page[] = {
#include "wireless_page.inc"
};

void memory(const char* stage) {
  ESP_LOGI("wireless", "%s free=%u largest=%u minimum=%u", stage, unsigned(esp_get_free_heap_size()),
           unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), unsigned(esp_get_minimum_free_heap_size()));
}

// Require exact directory entries, including case. This also excludes FAT
// short-name aliases for hidden or protected files.
bool exists_exact(const std::string& path) {
  size_t start = 8;  // /sdcard/
  while (start < path.size()) {
    auto end = path.find('/', start);
    auto name = path.substr(start, end - start);
    DIR* dir = opendir(path.substr(0, start - 1).c_str());
    if (!dir) return false;
    bool found = false;
    while (auto* entry = readdir(dir)) {
      if (entry->d_name == name) {
        found = true;
        break;
      }
    }
    closedir(dir);
    if (!found) return false;
    if (end == path.npos) break;
    start = end + 1;
  }
  return true;
}

std::string request_path(httpd_req_t* req) {
  const char* query = std::strchr(req->uri, '?');
  if (!query || std::strncmp(query, "?path=", 6)) return {};
  std::string decoded;
  for (auto p = query + 6; *p; ++p) {
    if (*p != '%') {
      decoded += *p;
      continue;
    }
    if (!p[1] || !p[2] || !isxdigit((unsigned char)p[1]) || !isxdigit((unsigned char)p[2])) return {};
    char hex[] = {p[1], p[2], 0};
    decoded += char(std::strtoul(hex, nullptr, 16));
    p += 2;
  }
  return allowed_path(decoded) ? "/sdcard" + decoded : "";
}

esp_err_t error(httpd_req_t* req, const char* status, const char* message) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Connection", "close");
  httpd_resp_sendstr(req, message);
  return ESP_FAIL;  // Discard unread PUT body, if any.
}

esp_err_t storage_error(httpd_req_t* req) {
  return error(req, "507 Insufficient Storage", "SD card error. Check available space.");
}

struct Session {
  DrawBuffer& buf;
  IInputSource& input;
  char ssid[24]{}, password[13]{}, token[33]{};
  unsigned uploads = 0;
  bool exiting = false;
  httpd_handle_t server = nullptr;
  esp_netif_t* ap = nullptr;
  bool initialized = false;

  // The HTTP task keeps the request alive while the main task exclusively
  // owns SD, display, index and scratch buffers. Only one handler runs at once.
  std::atomic<httpd_req_t*> pending{nullptr};
  std::atomic<bool> closing{false};
  esp_err_t result = ESP_FAIL;

  static esp_err_t dispatch(httpd_req_t* req) {
    auto& session = *static_cast<Session*>(req->user_ctx);
    session.pending.store(req);
    while (session.pending.load()) {
      if (session.closing.load()) return ESP_FAIL;
      vTaskDelay(1);
    }
    return session.result;
  }

  bool cancelled() {
    auto buttons = input.poll_buttons();
    exiting |= buttons.is_pressed(Button::Button0) || buttons.is_pressed(Button::Power);
    return exiting;
  }

  esp_err_t list(httpd_req_t* req, const std::string& path) {
    DIR* dir = opendir(path.c_str());
    if (!dir) return error(req, "404 Not Found", "Folder unavailable");
    httpd_resp_set_type(req, "application/json");
    std::string chunk = "[";
    bool first = true;
    bool ok = true;
    while (auto* ent = readdir(dir)) {
      if (cancelled()) { ok = false; break; }
      if (!allowed_component(ent->d_name)) continue;
      std::string full = path + (path.back() == '/' ? "" : "/") + ent->d_name;
      if (full.size() > 254) continue;
      bool folder = ent->d_type == DT_DIR;
      if (!folder && !BookIndex::is_book_path(full.c_str())) continue;
      // allowed_component excludes quotes, backslashes and control characters.
      if (!first) chunk += ',';
      first = false;
      chunk += folder ? "[1,\"" : "[0,\"";
      chunk += ent->d_name;
      chunk += "\"]";
      if (chunk.size() >= 1024) {
        ok = httpd_resp_send_chunk(req, chunk.data(), chunk.size()) == ESP_OK;
        if (!ok) break;
        chunk.clear();
      }
    }
    closedir(dir);
    if (!ok) return ESP_FAIL;
    chunk += ']';
    if (httpd_resp_send_chunk(req, chunk.data(), chunk.size()) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, nullptr, 0);
  }

  esp_err_t download(httpd_req_t* req, const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return storage_error(req);
    httpd_resp_set_type(req, "application/epub+zip");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment");
    char* data = reinterpret_cast<char*>(buf.scratch_buf1());
    bool ok = true;
    while (size_t n = fread(data, 1, 4096, f)) {
      if (cancelled() || httpd_resp_send_chunk(req, data, n) != ESP_OK) { ok = false; break; }
    }
    ok &= !ferror(f);
    fclose(f);
    return ok ? httpd_resp_send_chunk(req, nullptr, 0) : ESP_FAIL;
  }

  esp_err_t upload(httpd_req_t* req, const std::string& path) {
    if (!req->content_len) return error(req, "400 Bad Request", "Empty upload");
    FILE* f = fopen(partial, "wb");
    if (!f) return storage_error(req);
    struct Cleanup { ~Cleanup() { std::remove(partial); } } cleanup;
    char* data = reinterpret_cast<char*>(buf.scratch_buf1());
    size_t left = req->content_len;
    while (left && !cancelled()) {
      int n = httpd_req_recv(req, data, std::min<size_t>(left, 4096));
      if (n <= 0 || fwrite(data, 1, n, f) != size_t(n)) break;
      left -= n;
    }
    if (!close_written_file(f) || left) return storage_error(req);
    memory("upload");
    Book book;
    if (book.open(partial, buf.scratch_buf1(), buf.scratch_buf2(), false) != EpubError::Ok)
      return error(req, "422 Unprocessable Entity", "Cannot read EPUB metadata");
    auto meta = book.metadata();
    book.close();
    if (!invalidate_book(path) || !commit_file(partial, path)) return storage_error(req);
    ++uploads;
    if (!BookIndex::instance().index_metadata(path, index_file, meta.title, meta.author.value_or("")))
      return index_error(req);
    memory("indexed");
    return httpd_resp_sendstr(req, "OK");
  }

  esp_err_t index_error(httpd_req_t* req) {
    return error(req, "500 Internal Server Error", "File changed. Use Settings > Rebuild Book Index.");
  }

  esp_err_t handle(httpd_req_t* req) {
    char host[40]{};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK ||
        (strcmp(host, "192.168.4.1") && strcmp(host, "192.168.4.1:80")))
      return error(req, "403 Forbidden", "Use the address on the reader");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    std::string_view route(req->uri, strcspn(req->uri, "?"));
    if (route == "/") {
      httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
      return httpd_resp_send(req, reinterpret_cast<const char*>(page), sizeof(page));
    }
    if (route == "/api/status") {
      uint64_t total, free;
      if (esp_vfs_fat_info("/sdcard", &total, &free) != ESP_OK) return storage_error(req);
      char status[128];
      snprintf(status, sizeof(status), "{\"token\":\"%s\",\"freeMiB\":%u}", token, unsigned(free >> 20));
      httpd_resp_set_type(req, "application/json");
      return httpd_resp_sendstr(req, status);
    }
    if (req->method != HTTP_GET) {
      char supplied[sizeof(token)];
      if (httpd_req_get_hdr_value_str(req, "X-Session", supplied, sizeof(supplied)) != ESP_OK ||
          strcmp(supplied, token)) return error(req, "403 Forbidden", "Refresh this page to reconnect");
    }
    auto path = request_path(req);
    if (path.empty()) return error(req, "400 Bad Request", "Invalid or protected path");
    bool create = route == "/api/mkdir" || route == "/api/upload";
    if (!create && !exists_exact(path)) return error(req, "404 Not Found", "File or folder unavailable");
    if (route == "/api/files" && req->method == HTTP_GET) return list(req, path);
    if (route != "/api/mkdir" && !BookIndex::is_book_path(path.c_str()))
      return error(req, "400 Bad Request", "Select an EPUB");
    struct stat st{};
    if (!create && (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)))
      return error(req, "404 Not Found", "Book unavailable");
    if (route == "/api/download") return download(req, path);
    auto& index = BookIndex::instance();
    if (req->method == HTTP_DELETE) {
      if (!delete_file(path)) return storage_error(req);
      if (!index.remove_path(path, index_file)) return index_error(req);
      return httpd_resp_sendstr(req, "OK");
    }
    std::string dst = path;
    if (route == "/api/move") {
      if (!req->content_len || req->content_len > 247) return error(req, "400 Bad Request", "Invalid destination");
      std::string body(req->content_len, 0);
      for (size_t pos = 0; pos < body.size();) {
        int n = httpd_req_recv(req, body.data() + pos, body.size() - pos);
        if (n <= 0) return ESP_FAIL;
        pos += n;
      }
      dst = "/sdcard" + body;
      if (!allowed_path(body) || !BookIndex::is_book_path(dst.c_str()))
        return error(req, "400 Bad Request", "Choose a valid .epub destination");
    }
    if (!exists_exact(dst.substr(0, dst.rfind('/'))))
      return error(req, "404 Not Found", "Destination folder unavailable");
    if (stat(dst.c_str(), &st) == 0) return error(req, "409 Conflict", "Name already in use");
    if (errno != ENOENT) return storage_error(req);
    if (route == "/api/upload") return upload(req, dst);
    if (route == "/api/mkdir") {
      if (mkdir(dst.c_str(), 0775)) return storage_error(req);
    } else {
      if (!move_file(path, dst)) return storage_error(req);
      if (!index.rename_in_place(path, dst, index_file) && !index.index_file(dst, index_file, buf))
        return index_error(req);
    }
    return httpd_resp_sendstr(req, "OK");
  }

  esp_err_t start() {
    // lwIP is process-wide and ESP-IDF does not support deinitializing it.
    static bool ready = false;
    if (!ready) {
      if (nvs_flash_init() != ESP_OK || esp_netif_init() != ESP_OK) return ESP_FAIL;
      auto loop = esp_event_loop_create_default();
      if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE) return loop;
      ready = true;
    }
    esp_netif_config_t net = ESP_NETIF_DEFAULT_WIFI_AP();
    ap = esp_netif_new(&net);
    if (!ap || esp_netif_attach_wifi_ap(ap) != ESP_OK || esp_wifi_set_default_wifi_ap_handlers() != ESP_OK)
      return ESP_FAIL;
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    config.nvs_enable = 0;
    config.static_rx_buf_num = 4;
    config.dynamic_rx_buf_num = 8;
    config.dynamic_tx_buf_num = 8;
    config.rx_ba_win = 4;
    if (esp_wifi_init(&config) != ESP_OK) return ESP_FAIL;
    initialized = true;
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK || esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK)
      return ESP_FAIL;

    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_AP, mac) != ESP_OK) return ESP_FAIL;
    snprintf(ssid, sizeof(ssid), "Microreader-%02X%02X", mac[4], mac[5]);
    constexpr char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    for (size_t i = 0; i < sizeof(password) - 1; ++i) password[i] = alphabet[esp_random() % 32];
    wifi_config_t wifi{};
    strcpy(reinterpret_cast<char*>(wifi.ap.ssid), ssid);
    strcpy(reinterpret_cast<char*>(wifi.ap.password), password);
    wifi.ap.max_connection = 1;
    wifi.ap.authmode = WIFI_AUTH_WPA2_PSK;
    if (esp_wifi_set_config(WIFI_IF_AP, &wifi) != ESP_OK || esp_wifi_start() != ESP_OK) return ESP_FAIL;
    for (size_t i = 0; i < sizeof(token) - 1; ++i) token[i] = alphabet[esp_random() % 32];
    memory("hotspot");

    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_open_sockets = 3;
    http.lru_purge_enable = true;
    http.recv_wait_timeout = 5;
    http.send_wait_timeout = 5;
    if (httpd_start(&server, &http) != ESP_OK) return ESP_FAIL;
    struct Route { const char* path; httpd_method_t method; };
    const Route routes[] = {{"/", HTTP_GET}, {"/api/status", HTTP_GET}, {"/api/files", HTTP_GET},
                            {"/api/download", HTTP_GET}, {"/api/upload", HTTP_PUT}, {"/api/mkdir", HTTP_POST},
                            {"/api/move", HTTP_POST}, {"/api/files", HTTP_DELETE}};
    for (auto route : routes) {
      httpd_uri_t uri{};
      uri.uri = route.path;
      uri.method = route.method;
      uri.handler = dispatch;
      uri.user_ctx = this;
      if (httpd_register_uri_handler(server, &uri) != ESP_OK) return ESP_FAIL;
    }
    memory("http");
    return ESP_OK;
  }

  void stop() {
    closing.store(true);
    if (server) httpd_stop(server);
    if (initialized) esp_wifi_stop();
    if (ap) esp_netif_destroy_default_wifi(ap);
    if (initialized) esp_wifi_deinit();
    memory("stopped");
  }

  void draw(bool connected, const char* problem = nullptr) {
    buf.fill();
    const int x = buf.width() / 2;
    auto line = [&](int y, const char* text) { buf.draw_text_centered(x, y, text, true); };
    line(36, "Wireless Transfer");
    if (problem) {
      line(320, problem);
    } else {
      char text[100];
      snprintf(text, sizeof(text), "WIFI:T:WPA;S:%s;P:%s;;", ssid, password);
      uint8_t work[qrcodegen_BUFFER_LEN_FOR_VERSION(5)], qr[sizeof(work)];
      if (qrcodegen_encodeText(connected ? address : text, work, qr, qrcodegen_Ecc_MEDIUM, 1, 5,
                               qrcodegen_Mask_AUTO, true)) {
        int n = qrcodegen_getSize(qr);
        int scale = 260 / n;
        for (int row = 0; row < n; ++row)
          for (int col = 0; col < n; ++col)
            if (qrcodegen_getModule(qr, col, row))
              buf.fill_rect(x - n*scale/2 + col*scale, 240 - n*scale/2 + row*scale, scale, scale, false);
      }
      line(405, connected ? "Connected. Scan to open manager" : "Scan to join Wi-Fi");
      line(468, ssid);
      snprintf(text, sizeof(text), "Password   %s", password);
      line(504, text);
      line(572, address);
      snprintf(text, sizeof(text), "Books uploaded   %u", uploads);
      line(640, text);
    }
    line(buf.height() - 64, "Back to stop");
    buf.full_refresh();
  }
};
}  // namespace

void wireless_transfer(microreader::DrawBuffer& buf, microreader::IDisplay& display,
                       microreader::IInputSource& input, bool available) {
  Session s{buf, input};
  auto wait_display = [&] { while (display.is_busy()) vTaskDelay(1); };
  wait_display();
  auto rotation = buf.rotation();
  buf.set_rotation(microreader::Rotation::Deg90);
  memory("before");
  if (!available || s.start() != ESP_OK) {
    s.stop();
    s.draw(false, available ? "Could not start Wi-Fi" : "USB transfer busy");
    for (int i = 0; i < 60 && !s.cancelled(); ++i) vTaskDelay(pdMS_TO_TICKS(50));
  } else {
    std::remove(partial);
    bool connected = false;
    unsigned drawn = 0;
    s.draw(false);
    int64_t activity = esp_timer_get_time(), last_draw = activity, poll = 0;
    while (!s.cancelled() && esp_timer_get_time() - activity < 600LL * 1000000) {
      if (auto* req = s.pending.load()) {
        wait_display();
        s.result = s.handle(req);
        s.pending.store(nullptr);
        activity = esp_timer_get_time();
      }
      auto now = esp_timer_get_time();
      if (now >= poll) {
        poll = now + 500000;
        wifi_sta_list_t stations{};
        bool joined = esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num;
        if (joined != connected || (drawn != s.uploads && now - last_draw > 3000000)) {
          wait_display();
          connected = joined;
          drawn = s.uploads;
          s.draw(joined);
          last_draw = now;
        }
      }
      vTaskDelay(1);
    }
    s.stop();
  }
  wait_display();
  buf.reset_after_scratch();
  buf.set_rotation(rotation);
}
#endif
