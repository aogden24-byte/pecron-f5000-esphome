#pragma once
// PECRON F5000 BLE -> local-TCP gateway.
//
// Why this exists: firmware 2.1.0 only streams the full station status to a
// client subscribed for INDICATIONS. Home Assistant talks BLE through bleak,
// which on Linux can only subscribe NOTIFY for this characteristic, so it gets
// a battery-only stub. This component runs on the Atom (ESP32), where we can
// write the CCCD to 0x0002 (indicate) ourselves, pulls the real status, and
// re-serves it over the Pecron local TCP protocol on :6607 so the Pecron Plus
// integration's Wi-Fi transport reads it unchanged.
//
// The ESP never decodes the TSL. It decrypts each station report with the
// device auth key + the station session IV, keeps the plaintext TTLV bytes,
// and re-encrypts those same bytes under the IV it hands HA during HA's own
// handshake. Pure transport + crypto relay.
//
// Wire format (see ha-pecron ttlv.py): AA AA | LEN(2 BE) | CRC(1) |
// PACKET_ID(2 BE) | CMD(2 BE) | PAYLOAD, byte-stuffed after the sync word
// (insert 0x55 after any 0xAA followed by 0x55/0xAA). LEN counts unstuffed
// bytes after it. CRC = byte-sum of packet_id+cmd+payload. After login the
// read/write/report payloads are AES-128-CBC/PKCS7 with the auth key and the
// 16-byte IV = first 16 bytes of the ASCII random from the handshake.

#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include "esphome/components/ble_client/ble_client.h"
#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"

#include <esp_gattc_api.h>
#include <esp_gatt_defs.h>
#include <mbedtls/aes.h>
#include <mbedtls/sha256.h>

#include <lwip/sockets.h>
#include <fcntl.h>
#include <cerrno>

#include <array>
#include <string>
#include <vector>

namespace esphome {
namespace pecron_gateway {

static const char *const TAG = "pecron_gw";

// Pecron commands.
static const uint16_t CMD_READ = 0x0011;
static const uint16_t CMD_ACK = 0x0012;
static const uint16_t CMD_WRITE = 0x0013;
static const uint16_t CMD_REPORT = 0x0014;
static const uint16_t CMD_RANDOM_REQ = 0x7032;
static const uint16_t CMD_RANDOM_RESP = 0x7033;
static const uint16_t CMD_LOGIN_REQ = 0x7034;
static const uint16_t CMD_LOGIN_RESP = 0x7035;
static const uint16_t CMD_REPORT_ALT = 0x7036;  // firmware 2.1.0 report frame

// GATT: the characteristic Pecron uses for TTLV, and the CCCD.
static const uint16_t CHAR_UUID16 = 0x9C40;
static const uint16_t CCCD_UUID16 = 0x2902;

// Station-side poll/collect timing.
static const uint32_t HANDSHAKE_TIMEOUT_MS = 8000;
static const uint32_t FIRST_REPORT_TIMEOUT_MS = 12000;
static const uint32_t REPORT_GAP_MS = 1500;   // quiet gap that ends a collect

enum class StationState {
  IDLE,          // not connected / waiting for the BLE link
  SUBSCRIBING,   // registering for notify + writing the indicate CCCD
  HANDSHAKE_RANDOM,
  HANDSHAKE_LOGIN,
  READING,       // 0x0011 sent, collecting report frames
  READY,         // a fresh payload set is held; waiting for the next poll
};

// Incremental splitter for the stuffed-frame byte stream (BLE indications or
// a TCP stream both arrive in arbitrary chunks).
class Reassembler {
 public:
  void feed(const uint8_t *data, size_t len) { buf_.insert(buf_.end(), data, data + len); }

  // Pop the next complete raw (still-stuffed) frame, or return false.
  bool next(std::vector<uint8_t> &out) {
    while (true) {
      // Find the AA AA sync word.
      size_t start = 0;
      bool found = false;
      for (; start + 1 < buf_.size(); start++) {
        if (buf_[start] == 0xAA && buf_[start + 1] == 0xAA) { found = true; break; }
      }
      if (!found) {
        // Keep a trailing lone 0xAA; drop the rest.
        if (!buf_.empty() && buf_.back() == 0xAA) buf_ = {0xAA};
        else buf_.clear();
        return false;
      }
      if (start) buf_.erase(buf_.begin(), buf_.begin() + start);
      int end = stuffed_frame_end_(buf_);
      if (end < 0) return false;  // incomplete; wait for more bytes
      out.assign(buf_.begin(), buf_.begin() + end);
      buf_.erase(buf_.begin(), buf_.begin() + end);
      return true;
    }
  }

  void clear() { buf_.clear(); }

 private:
  // End index of the stuffed frame at buf[0]; -1 if incomplete. LEN counts
  // unstuffed bytes, so 0x55 inserted after 0xAA is skipped while counting.
  static int stuffed_frame_end_(const std::vector<uint8_t> &buf) {
    int unstuffed = 0, needed = 2;
    uint8_t len_bytes[2];
    int len_n = 0;
    int prev = -1;
    size_t i = 2;
    while (unstuffed < needed) {
      if (i >= buf.size()) return -1;
      uint8_t b = buf[i++];
      if (prev == 0xAA && b == 0x55) { prev = -1; continue; }
      unstuffed++;
      prev = b;
      if (needed == 2) {
        len_bytes[len_n++] = b;
        if (len_n == 2) needed = 2 + ((len_bytes[0] << 8) | len_bytes[1]);
      }
    }
    return (int) i;
  }

  std::vector<uint8_t> buf_;
};

class PecronGateway : public Component, public ble_client::BLEClientNode {
 public:
  void set_auth_key_hex(const std::string &hex) { this->auth_key_ = hex_to_bytes_(hex); }
  void set_tcp_port(uint16_t port) { this->tcp_port_ = port; }
  void set_read_interval(uint32_t ms) { this->read_interval_ms_ = ms; }

  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void setup() override {
    this->listen_fd_ = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (this->listen_fd_ < 0) {
      ESP_LOGE(TAG, "socket() failed");
      return;
    }
    int yes = 1;
    lwip_setsockopt(this->listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = lwip_htonl(INADDR_ANY);
    addr.sin_port = lwip_htons(this->tcp_port_);
    if (lwip_bind(this->listen_fd_, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
      ESP_LOGE(TAG, "bind(:%u) failed", this->tcp_port_);
      lwip_close(this->listen_fd_);
      this->listen_fd_ = -1;
      return;
    }
    lwip_listen(this->listen_fd_, 1);
    lwip_fcntl(this->listen_fd_, F_SETFL, O_NONBLOCK);
    ESP_LOGI(TAG, "TTLV TCP server listening on :%u", this->tcp_port_);
  }

  void dump_config() override {
    ESP_LOGCONFIG(TAG, "Pecron gateway: tcp_port=%u read_interval=%ums auth_key=%u bytes",
                  this->tcp_port_, this->read_interval_ms_, (unsigned) this->auth_key_.size());
  }

  void loop() override {
    this->drive_station_();
    this->drive_tcp_();
  }

  // ---- BLE (station side) ------------------------------------------------

  void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param) override {
    this->gattc_if_ = gattc_if;
    switch (event) {
      case ESP_GATTC_DISCONNECT_EVT:
        this->station_ = StationState::IDLE;
        this->char_handle_ = 0;
        this->cccd_handle_ = 0;
        this->rx_.clear();
        break;

      case ESP_GATTC_SEARCH_CMPL_EVT: {
        // Find the TTLV characteristic + its CCCD by 16-bit UUID, with no need
        // to know the vendor service UUID.
        if (!this->resolve_handles_(gattc_if)) {
          ESP_LOGW(TAG, "characteristic 0x%04X not found on device", CHAR_UUID16);
          break;
        }
        esp_ble_gattc_register_for_notify(gattc_if, this->parent()->get_remote_bda(),
                                          this->char_handle_);
        this->station_ = StationState::SUBSCRIBING;
        this->node_state = esp32_ble_tracker::ClientState::ESTABLISHED;
        break;
      }

      case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        // The point of the whole component: subscribe INDICATE (0x0002), which
        // bleak-on-Linux will not do for this notify+indicate characteristic.
        ESP_LOGI(TAG, "register-for-notify status=%d; writing indicate CCCD to 0x%04x",
                 param->reg_for_notify.status, this->cccd_handle_);
        uint8_t ind_en[2] = {0x02, 0x00};
        esp_err_t rc = esp_ble_gattc_write_char_descr(
            gattc_if, this->parent()->get_conn_id(), this->cccd_handle_, sizeof(ind_en), ind_en,
            ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        ESP_LOGI(TAG, "CCCD write call rc=%d", rc);
        break;
      }

      case ESP_GATTC_WRITE_DESCR_EVT:
        // CCCD written -> begin the handshake.
        ESP_LOGI(TAG, "CCCD write done status=%d handle=0x%04x; starting handshake",
                 param->write.status, param->write.handle);
        this->start_handshake_(gattc_if);
        break;

      case ESP_GATTC_NOTIFY_EVT: {
        ESP_LOGI(TAG, "notify handle=0x%04x len=%u is_notify=%d", param->notify.handle,
                 param->notify.value_len, param->notify.is_notify);
        if (param->notify.handle != this->char_handle_) break;
        this->rx_.feed(param->notify.value, param->notify.value_len);
        this->last_rx_ms_ = millis();
        this->process_station_frames_(gattc_if);
        break;
      }

      default:
        break;
    }
  }

 protected:
  // --- handle discovery via ESP-IDF attribute tables ---
  bool resolve_handles_(esp_gatt_if_t gattc_if) {
    uint16_t conn = this->parent()->get_conn_id();
    esp_bt_uuid_t cuuid = {};
    cuuid.len = ESP_UUID_LEN_16;
    cuuid.uuid.uuid16 = CHAR_UUID16;
    esp_gattc_char_elem_t chr;
    uint16_t count = 1;
    if (esp_ble_gattc_get_char_by_uuid(gattc_if, conn, 0x0001, 0xFFFF, cuuid, &chr, &count) != ESP_OK ||
        count == 0)
      return false;
    this->char_handle_ = chr.char_handle;

    esp_bt_uuid_t duuid = {};
    duuid.len = ESP_UUID_LEN_16;
    duuid.uuid.uuid16 = CCCD_UUID16;
    esp_gattc_descr_elem_t descr;
    uint16_t dcount = 1;
    if (esp_ble_gattc_get_descr_by_char_handle(gattc_if, conn, this->char_handle_, duuid, &descr,
                                               &dcount) != ESP_OK ||
        dcount == 0)
      return false;
    this->cccd_handle_ = descr.handle;
    ESP_LOGI(TAG, "resolved char handle 0x%04X, CCCD 0x%04X", this->char_handle_, this->cccd_handle_);
    return true;
  }

  void write_char_(esp_gatt_if_t gattc_if, const std::vector<uint8_t> &frame) {
    esp_ble_gattc_write_char(gattc_if, this->parent()->get_conn_id(), this->char_handle_,
                             frame.size(), const_cast<uint8_t *>(frame.data()),
                             ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
  }

  void start_handshake_(esp_gatt_if_t gattc_if) {
    this->rx_.clear();
    this->station_ = StationState::HANDSHAKE_RANDOM;
    this->phase_start_ms_ = millis();
    this->write_char_(gattc_if, build_frame_(CMD_RANDOM_REQ, {}));
  }

  void process_station_frames_(esp_gatt_if_t gattc_if) {
    std::vector<uint8_t> raw;
    while (this->rx_.next(raw)) {
      uint16_t cmd;
      std::vector<uint8_t> payload;
      if (!parse_frame_(raw, cmd, payload)) continue;
      ESP_LOGI(TAG, "rx cmd 0x%04x len %u (state %d)", cmd, (unsigned) payload.size(),
               (int) this->station_);

      // Relay the station's reply to a forwarded control write as the ack HA
      // is waiting on.
      if (this->awaiting_write_ack_ &&
          (cmd == CMD_ACK || cmd == CMD_REPORT || cmd == CMD_REPORT_ALT)) {
        this->send_ha_(build_frame_(CMD_ACK, {}));
        this->awaiting_write_ack_ = false;
        continue;
      }

      if (this->station_ == StationState::HANDSHAKE_RANDOM && cmd == CMD_RANDOM_RESP) {
        std::string rnd;
        if (!extract_random_(payload, rnd)) {
          ESP_LOGW(TAG, "no random in 0x7033");
          return;
        }
        this->station_iv_ = make_iv_(rnd);
        this->station_ = StationState::HANDSHAKE_LOGIN;
        this->phase_start_ms_ = millis();
        this->write_char_(gattc_if, build_frame_(CMD_LOGIN_REQ, login_payload_(rnd)));
      } else if (this->station_ == StationState::HANDSHAKE_LOGIN && cmd == CMD_LOGIN_RESP) {
        this->station_ = StationState::READING;
        this->collecting_ = true;
        this->chunks_building_.clear();
        this->phase_start_ms_ = millis();
        this->last_rx_ms_ = millis();
        ESP_LOGI(TAG, "login ok; sending 0x0011 read");
        this->write_char_(gattc_if, build_frame_(CMD_READ, {}));
      } else if (this->station_ == StationState::READING &&
                 (cmd == CMD_REPORT || cmd == CMD_ACK || cmd == CMD_REPORT_ALT)) {
        std::vector<uint8_t> plain;
        if (!payload.empty() && (payload.size() % 16) == 0 &&
            aes_cbc_decrypt_(this->station_iv_, payload, plain) && !plain.empty()) {
          this->chunks_building_.push_back(plain);
        }
        this->last_rx_ms_ = millis();
      }
    }
  }

  void drive_station_() {
    uint32_t now = millis();
    // Only run the handshake/read machine once the BLE link is established.
    if (this->node_state != esp32_ble_tracker::ClientState::ESTABLISHED) return;
    esp_gatt_if_t gattc_if = this->parent()->get_gattc_if();

    switch (this->station_) {
      case StationState::HANDSHAKE_RANDOM:
      case StationState::HANDSHAKE_LOGIN:
        if (now - this->phase_start_ms_ > HANDSHAKE_TIMEOUT_MS) {
          ESP_LOGW(TAG, "handshake timeout; retrying");
          this->start_handshake_(gattc_if);
        }
        break;

      case StationState::READING: {
        bool have = !this->chunks_building_.empty();
        bool quiet = now - this->last_rx_ms_ > (have ? REPORT_GAP_MS : FIRST_REPORT_TIMEOUT_MS);
        if (quiet) {
          if (have) {
            this->chunks_ = this->chunks_building_;
            this->have_data_ = true;
            ESP_LOGD(TAG, "station read: %u payload chunk(s)", (unsigned) this->chunks_.size());
          } else {
            ESP_LOGW(TAG, "station read produced no report frames");
          }
          this->collecting_ = false;
          this->station_ = StationState::READY;
          this->next_read_ms_ = now + this->read_interval_ms_;
        }
        break;
      }

      case StationState::READY:
        if ((int32_t)(now - this->next_read_ms_) >= 0) {
          this->station_ = StationState::READING;
          this->collecting_ = true;
          this->chunks_building_.clear();
          this->last_rx_ms_ = now;
          this->phase_start_ms_ = now;
          this->write_char_(gattc_if, build_frame_(CMD_READ, {}));
        }
        break;

      default:
        break;
    }
  }

  // ---- TCP (HA side) -----------------------------------------------------

  void close_client_() {
    if (this->client_fd_ >= 0) {
      lwip_close(this->client_fd_);
      this->client_fd_ = -1;
    }
  }

  void drive_tcp_() {
    if (this->listen_fd_ < 0) return;
    // Accept one client (the integration) when we don't already have one.
    if (this->client_fd_ < 0) {
      int fd = lwip_accept(this->listen_fd_, nullptr, nullptr);
      if (fd >= 0) {
        lwip_fcntl(fd, F_SETFL, O_NONBLOCK);
        int one = 1;
        lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        this->client_fd_ = fd;
        this->tcp_rx_.clear();
        this->tcp_logged_in_ = false;
        ESP_LOGI(TAG, "HA client connected");
      }
    }
    if (this->client_fd_ < 0) return;

    uint8_t b[256];
    while (true) {
      int n = lwip_recv(this->client_fd_, b, sizeof(b), 0);
      if (n > 0) {
        this->tcp_rx_.feed(b, n);
        continue;
      }
      if (n == 0) {  // peer closed
        this->close_client_();
        return;
      }
      if (errno != EWOULDBLOCK && errno != EAGAIN)
        this->close_client_();  // real error: drop the dead socket
      break;  // n < 0: would-block (normal) or error handled above
    }
    std::vector<uint8_t> raw;
    while (this->tcp_rx_.next(raw)) {
      uint16_t cmd;
      std::vector<uint8_t> payload;
      if (!parse_frame_(raw, cmd, payload)) continue;
      this->handle_ha_frame_(cmd, payload);
    }
  }

  void send_ha_(const std::vector<uint8_t> &frame) {
    if (this->client_fd_ >= 0)
      lwip_send(this->client_fd_, frame.data(), frame.size(), 0);
  }

  void handle_ha_frame_(uint16_t cmd, const std::vector<uint8_t> &payload) {
    switch (cmd) {
      case CMD_RANDOM_REQ: {
        std::string rnd = random_ascii_(16);
        this->ha_iv_ = make_iv_(rnd);
        this->send_ha_(build_frame_(CMD_RANDOM_RESP, bytes_field_(1, rnd)));
        break;
      }
      case CMD_LOGIN_REQ:
        // Private gateway: accept the login (empty 0x7035 = success).
        this->tcp_logged_in_ = true;
        this->send_ha_(build_frame_(CMD_LOGIN_RESP, {}));
        break;
      case CMD_READ: {
        if (!this->have_data_) {
          ESP_LOGD(TAG, "HA read but no station data yet");
          break;
        }
        // Re-encrypt each stored plaintext chunk under HA's session IV and
        // send it back as a report frame; HA merges them.
        for (auto &chunk : this->chunks_) {
          std::vector<uint8_t> enc;
          if (aes_cbc_encrypt_(this->ha_iv_, chunk, enc))
            this->send_ha_(build_frame_(CMD_REPORT, enc));
        }
        break;
      }
      case CMD_WRITE: {
        // Forward an explicit control (e.g. AC on/off) to the station: decrypt
        // under HA's session IV, re-encrypt under the live station IV, and
        // write it on the BLE link. The station's reply is relayed back as the
        // ack by process_station_frames_ (awaiting_write_ack_). Only writes HA
        // explicitly sends are forwarded; the gateway never writes on its own.
        std::vector<uint8_t> plain;
        bool session_up = (this->station_ == StationState::READY ||
                           this->station_ == StationState::READING);
        if (session_up && !payload.empty() && (payload.size() % 16) == 0 &&
            aes_cbc_decrypt_(this->ha_iv_, payload, plain) && !plain.empty()) {
          std::vector<uint8_t> enc;
          if (aes_cbc_encrypt_(this->station_iv_, plain, enc)) {
            this->write_char_(this->gattc_if_, build_frame_(CMD_WRITE, enc));
            this->awaiting_write_ack_ = true;
            break;
          }
        }
        // No live session or unusable payload: ack anyway so HA doesn't hang;
        // the next status read reflects the real state.
        this->send_ha_(build_frame_(CMD_ACK, {}));
        break;
      }
      default:
        break;
    }
  }

  // ---- framing -----------------------------------------------------------

  static std::vector<uint8_t> stuff_(const std::vector<uint8_t> &f) {
    std::vector<uint8_t> out(f.begin(), f.begin() + 2);
    for (size_t i = 2; i < f.size(); i++) {
      out.push_back(f[i]);
      if (f[i] == 0xAA && i + 1 < f.size() && (f[i + 1] == 0x55 || f[i + 1] == 0xAA))
        out.push_back(0x55);
    }
    return out;
  }

  static std::vector<uint8_t> unstuff_(const std::vector<uint8_t> &f) {
    std::vector<uint8_t> out(f.begin(), f.begin() + 2);
    size_t i = 2;
    while (i < f.size()) {
      out.push_back(f[i]);
      if (f[i] == 0xAA && i + 1 < f.size() && f[i + 1] == 0x55)
        i += 2;
      else
        i += 1;
    }
    return out;
  }

  static std::vector<uint8_t> build_frame_(uint16_t cmd, const std::vector<uint8_t> &payload,
                                           uint16_t packet_id = 1) {
    std::vector<uint8_t> inner;
    inner.push_back(packet_id >> 8);
    inner.push_back(packet_id & 0xFF);
    inner.push_back(cmd >> 8);
    inner.push_back(cmd & 0xFF);
    inner.insert(inner.end(), payload.begin(), payload.end());
    uint8_t crc = 0;
    for (uint8_t v : inner) crc = (uint8_t)(crc + v);
    uint16_t len = inner.size() + 1;  // + CRC byte
    std::vector<uint8_t> frame = {0xAA, 0xAA, (uint8_t)(len >> 8), (uint8_t)(len & 0xFF), crc};
    frame.insert(frame.end(), inner.begin(), inner.end());
    return stuff_(frame);
  }

  static bool parse_frame_(const std::vector<uint8_t> &raw, uint16_t &cmd,
                           std::vector<uint8_t> &payload) {
    std::vector<uint8_t> d = unstuff_(raw);
    if (d.size() < 9 || d[0] != 0xAA || d[1] != 0xAA) return false;
    uint16_t length = (d[2] << 8) | d[3];
    size_t end = 4 + length;
    if (d.size() < end) return false;
    // inner = d[5 .. end); first 2 = packet_id, next 2 = cmd, rest = payload.
    cmd = (d[7] << 8) | d[8];
    payload.assign(d.begin() + 9, d.begin() + end);
    return true;
  }

  // Minimal TTLV scan: pull bytes field id 1 (the ASCII random) from a 0x7033.
  static bool extract_random_(const std::vector<uint8_t> &p, std::string &out) {
    size_t i = 0, n = p.size();
    while (i + 2 <= n) {
      uint16_t tag = (p[i] << 8) | p[i + 1];
      uint16_t fid = (tag >> 3) & 0x1FFF;
      uint8_t type = tag & 0x07;
      i += 2;
      if (type == 0 || type == 1) {
        continue;
      } else if (type == 2) {  // NUM
        if (i >= n) break;
        uint8_t meta = p[i++];
        uint8_t cnt = (meta & 0x07) + 1;
        i += cnt;
      } else if (type == 3 || type == 5) {  // BYTES
        if (i + 2 > n) break;
        uint16_t len = (p[i] << 8) | p[i + 1];
        i += 2;
        if (i + len > n) break;
        if (fid == 1) {
          out.assign((const char *) &p[i], len);
          return true;
        }
        i += len;
      } else if (type == 4) {  // STRUCT header
        i += 2;
      } else {
        break;
      }
    }
    return false;
  }

  static std::vector<uint8_t> bytes_field_(uint16_t fid, const std::string &s) {
    uint16_t tag = (fid << 3) | 3;
    std::vector<uint8_t> out = {(uint8_t)(tag >> 8), (uint8_t)(tag & 0xFF),
                                (uint8_t)(s.size() >> 8), (uint8_t)(s.size() & 0xFF)};
    out.insert(out.end(), s.begin(), s.end());
    return out;
  }

  // ---- crypto ------------------------------------------------------------

  // login proof: bytes field id 2 = ASCII-hex SHA-256("<authkeyhex>;<random>")
  std::vector<uint8_t> login_payload_(const std::string &rnd) {
    std::string msg = bytes_to_hex_(this->auth_key_) + ";" + rnd;
    uint8_t digest[32];
    mbedtls_sha256((const uint8_t *) msg.data(), msg.size(), digest, 0);
    std::string hex = bytes_to_hex_(std::vector<uint8_t>(digest, digest + 32));
    return bytes_field_(2, hex);
  }

  static std::array<uint8_t, 16> make_iv_(const std::string &rnd) {
    std::array<uint8_t, 16> iv{};
    for (size_t i = 0; i < 16 && i < rnd.size(); i++) iv[i] = (uint8_t) rnd[i];
    return iv;
  }

  bool aes_cbc_decrypt_(const std::array<uint8_t, 16> &iv, const std::vector<uint8_t> &in,
                        std::vector<uint8_t> &out) {
    if (this->auth_key_.size() != 16 || in.empty() || (in.size() % 16)) return false;
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_dec(&ctx, this->auth_key_.data(), 128);
    std::vector<uint8_t> buf(in.size());
    uint8_t iv_copy[16];
    memcpy(iv_copy, iv.data(), 16);
    int rc = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_DECRYPT, in.size(), iv_copy,
                                   in.data(), buf.data());
    mbedtls_aes_free(&ctx);
    if (rc != 0) return false;
    uint8_t pad = buf.back();  // PKCS7
    if (pad == 0 || pad > 16 || pad > buf.size()) return false;
    buf.resize(buf.size() - pad);
    out.swap(buf);
    return true;
  }

  bool aes_cbc_encrypt_(const std::array<uint8_t, 16> &iv, const std::vector<uint8_t> &in,
                        std::vector<uint8_t> &out) {
    if (this->auth_key_.size() != 16) return false;
    uint8_t pad = 16 - (in.size() % 16);  // PKCS7, always 1..16
    std::vector<uint8_t> buf(in.begin(), in.end());
    buf.insert(buf.end(), pad, pad);
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_enc(&ctx, this->auth_key_.data(), 128);
    out.resize(buf.size());
    uint8_t iv_copy[16];
    memcpy(iv_copy, iv.data(), 16);
    int rc = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_ENCRYPT, buf.size(), iv_copy,
                                   buf.data(), out.data());
    mbedtls_aes_free(&ctx);
    return rc == 0;
  }

  // ---- helpers -----------------------------------------------------------

  static std::vector<uint8_t> hex_to_bytes_(const std::string &hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
      out.push_back((uint8_t) strtol(hex.substr(i, 2).c_str(), nullptr, 16));
    return out;
  }

  static std::string bytes_to_hex_(const std::vector<uint8_t> &b) {
    static const char *h = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (uint8_t v : b) { s.push_back(h[v >> 4]); s.push_back(h[v & 0xF]); }
    return s;
  }

  static std::string random_ascii_(size_t len) {
    static const char *h = "0123456789abcdef";
    std::string s;
    s.reserve(len);
    for (size_t i = 0; i < len; i++) s.push_back(h[esp_random() & 0xF]);
    return s;
  }

  // config
  std::vector<uint8_t> auth_key_;
  uint16_t tcp_port_ = 6607;
  uint32_t read_interval_ms_ = 20000;

  // BLE station state
  StationState station_ = StationState::IDLE;
  uint16_t char_handle_ = 0;
  uint16_t cccd_handle_ = 0;
  std::array<uint8_t, 16> station_iv_{};
  Reassembler rx_;
  uint32_t phase_start_ms_ = 0;
  uint32_t last_rx_ms_ = 0;
  uint32_t next_read_ms_ = 0;
  bool collecting_ = false;
  std::vector<std::vector<uint8_t>> chunks_building_;

  // latest decrypted station payload chunks (served to HA)
  std::vector<std::vector<uint8_t>> chunks_;
  bool have_data_ = false;

  // TCP/HA state
  int listen_fd_ = -1;
  int client_fd_ = -1;
  Reassembler tcp_rx_;
  std::array<uint8_t, 16> ha_iv_{};
  bool tcp_logged_in_ = false;

  esp_gatt_if_t gattc_if_ = 0;
  bool awaiting_write_ack_ = false;
};

}  // namespace pecron_gateway
}  // namespace esphome
