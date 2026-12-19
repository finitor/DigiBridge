#include "sdkconfig.h"

#if CONFIG_DIGIBRIDGE_TCI_RX && CONFIG_DIGIBRIDGE_WEB_UI

#include "web_ui.h"
#include "tci_rx.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"
#include "nvs.h"

static const char *TAG = "web_ui";

static constexpr const char *kAuthNvsNamespace = "web_auth";
static constexpr const char *kAuthNvsUserKey = "user";
static constexpr const char *kAuthNvsSaltKey = "salt";
static constexpr const char *kAuthNvsHashKey = "hash";
static constexpr size_t kSaltLen = 16;
static constexpr size_t kHashLen = 32;
static constexpr int kHashRounds = 1000;

struct WebAuthState {
    bool configured = false;
    char user[33] = {};
    uint8_t salt[kSaltLen] = {};
    uint8_t hash[kHashLen] = {};
};

static portMUX_TYPE auth_mux = portMUX_INITIALIZER_UNLOCKED;
static WebAuthState auth_state;

static void compute_password_hash(const uint8_t salt[kSaltLen], const char *password,
                                  uint8_t out_hash[kHashLen])
{
    uint8_t digest[kHashLen] = {};
    size_t digest_len = 0;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    psa_hash_setup(&op, PSA_ALG_SHA_256);
    psa_hash_update(&op, salt, kSaltLen);
    psa_hash_update(&op, reinterpret_cast<const uint8_t *>(password), std::strlen(password));
    psa_hash_finish(&op, digest, sizeof(digest), &digest_len);
    for (int round = 1; round < kHashRounds; ++round) {
        op = PSA_HASH_OPERATION_INIT;
        psa_hash_setup(&op, PSA_ALG_SHA_256);
        psa_hash_update(&op, digest, kHashLen);
        psa_hash_update(&op, salt, kSaltLen);
        psa_hash_finish(&op, digest, sizeof(digest), &digest_len);
    }
    std::memcpy(out_hash, digest, kHashLen);
    std::memset(digest, 0, sizeof(digest));
}

static bool constant_time_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

static void load_web_auth_from_nvs()
{
    nvs_handle_t handle = 0;
    if (nvs_open(kAuthNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    WebAuthState loaded = {};
    size_t user_len = sizeof(loaded.user);
    size_t salt_len = kSaltLen;
    size_t hash_len = kHashLen;
    const bool ok =
        (nvs_get_str(handle, kAuthNvsUserKey, loaded.user, &user_len) == ESP_OK &&
         std::strlen(loaded.user) > 0 &&
         nvs_get_blob(handle, kAuthNvsSaltKey, loaded.salt, &salt_len) == ESP_OK &&
         salt_len == kSaltLen &&
         nvs_get_blob(handle, kAuthNvsHashKey, loaded.hash, &hash_len) == ESP_OK &&
         hash_len == kHashLen);
    nvs_close(handle);
    if (ok) {
        loaded.configured = true;
        portENTER_CRITICAL(&auth_mux);
        auth_state = loaded;
        portEXIT_CRITICAL(&auth_mux);
        ESP_LOGI(TAG, "Web UI login credentials loaded for user '%s'", loaded.user);
    }
}

bool web_ui_auth_configured()
{
    portENTER_CRITICAL(&auth_mux);
    const bool cfg = auth_state.configured;
    portEXIT_CRITICAL(&auth_mux);
    return cfg;
}

bool web_ui_auth_username(char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return false;
    }
    portENTER_CRITICAL(&auth_mux);
    const bool cfg = auth_state.configured;
    if (cfg) {
        std::snprintf(out, out_size, "%s", auth_state.user);
    } else {
        out[0] = '\0';
    }
    portEXIT_CRITICAL(&auth_mux);
    return cfg;
}

esp_err_t web_ui_set_auth(const char *username, const char *password)
{
    if (!username || !password) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t ulen = std::strlen(username);
    const size_t plen = std::strlen(password);
    if (ulen == 0 || ulen >= sizeof(auth_state.user) || std::strchr(username, ':') != nullptr ||
        plen < 6 || plen > 63) {
        return ESP_ERR_INVALID_ARG;
    }
    WebAuthState next = {};
    next.configured = true;
    std::snprintf(next.user, sizeof(next.user), "%s", username);
    esp_fill_random(next.salt, kSaltLen);
    compute_password_hash(next.salt, password, next.hash);

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kAuthNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, kAuthNvsUserKey, next.user);
    if (err == ESP_OK) err = nvs_set_blob(handle, kAuthNvsSaltKey, next.salt, kSaltLen);
    if (err == ESP_OK) err = nvs_set_blob(handle, kAuthNvsHashKey, next.hash, kHashLen);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    portENTER_CRITICAL(&auth_mux);
    auth_state = next;
    portEXIT_CRITICAL(&auth_mux);
    return ESP_OK;
}

esp_err_t web_ui_clear_auth()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kAuthNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t e = nvs_erase_all(handle);
    if (e == ESP_OK) {
        e = nvs_commit(handle);
    }
    nvs_close(handle);
    if (e != ESP_OK) {
        return e;
    }
    portENTER_CRITICAL(&auth_mux);
    auth_state = {};
    portEXIT_CRITICAL(&auth_mux);
    return ESP_OK;
}

static bool check_web_auth(httpd_req_t *req)
{
    WebAuthState snap = {};
    portENTER_CRITICAL(&auth_mux);
    snap = auth_state;
    portEXIT_CRITICAL(&auth_mux);

    if (!snap.configured) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_send(
            req,
            "Web UI locked: set username and password on the USB serial console using 'web auth'.\n",
            HTTPD_RESP_USE_STRLEN);
        return false;
    }

    char hdr[160] = {};
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        std::strncmp(hdr, "Basic ", 6) == 0) {
        uint8_t decoded[120] = {};
        size_t out_len = 0;
        const char *b64 = hdr + 6;
        if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &out_len,
                                  reinterpret_cast<const uint8_t *>(b64),
                                  std::strlen(b64)) == 0) {
            decoded[out_len] = '\0';
            char *colon = std::strchr(reinterpret_cast<char *>(decoded), ':');
            if (colon) {
                *colon = '\0';
                const char *in_user = reinterpret_cast<const char *>(decoded);
                const char *in_pass = colon + 1;
                uint8_t candidate_hash[kHashLen] = {};
                compute_password_hash(snap.salt, in_pass, candidate_hash);
                const bool user_ok = (std::strcmp(in_user, snap.user) == 0);
                const bool pass_ok = constant_time_eq(candidate_hash, snap.hash, kHashLen);
                std::memset(candidate_hash, 0, sizeof(candidate_hash));
                std::memset(decoded, 0, sizeof(decoded));
                if (user_ok && pass_ok) {
                    return true;
                }
            }
        }
        std::memset(decoded, 0, sizeof(decoded));
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"DigiBridge\"");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, "Authentication required.\n", HTTPD_RESP_USE_STRLEN);
    return false;
}

static const char kIndexHtml[] = R"html(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DigiBridge</title>
<style>
body{font-family:system-ui,sans-serif;max-width:56em;margin:1em auto;padding:0 1em;color:#1b1f23;background:#fafafa}
h1{margin:.2em 0 .1em}
h2{margin:1.1em 0 .4em;font-size:1.1em;border-bottom:1px solid #ddd;padding-bottom:.2em}
.note{color:#555;font-size:.9em;margin:.2em 0 .8em}
pre{background:#111;color:#e6edf3;padding:.75em;border-radius:6px;white-space:pre-wrap;overflow-x:auto;font-size:.9em}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(16em,1fr));gap:.75em}
.card{background:#fff;border:1px solid #ddd;border-radius:6px;padding:.75em}
.row{display:flex;gap:.4em;flex-wrap:wrap;align-items:center;margin:.35em 0}
input,select{padding:.35em .5em;border:1px solid #bbb;border-radius:4px}
button{padding:.38em .7em;border:1px solid #888;border-radius:4px;background:#f0f0f0;cursor:pointer}
button:hover{background:#e2e2e2}
button.warn{background:#fff0f0;border-color:#c66;color:#900}
</style>
</head>
<body>
<h1>DigiBridge</h1>
<p class="note">ESP32-S3 TCI &amp; Icom LAN Bridge — HTTP Basic login enabled (set/reset password via USB serial console only).</p>

<h2>Status <button type="button" onclick="refreshStatus()">Refresh</button></h2>
<pre id="status">Loading...</pre>

<h2>Quick Controls</h2>
<div class="grid">
  <div class="card">
    <strong>Protocol &amp; Rig Profile</strong>
    <div class="row">
      <label>Protocol
        <select id="protoSel">
          <option value="both">Both (TCI + Icom LAN)</option>
          <option value="tci">TCI only</option>
          <option value="icom">Icom LAN only</option>
        </select>
      </label>
      <button type="button" onclick="run('proto '+protoSel.value)">Apply</button>
    </div>
    <div class="row">
      <label>Rig CAT
        <select id="rigSel">
          <option value="K3">Elecraft K3</option>
          <option value="G90">Xiegu G90 (DE-19)</option>
          <option value="FT991A">Yaesu FT-991A (built-in USB)</option>
        </select>
      </label>
      <button type="button" onclick="run('rig '+rigSel.value)">Apply</button>
    </div>
  </div>

  <div class="card">
    <strong>Audio Levels</strong>
    <div class="row">
      <label>RX % <input id="rxPct" type="number" min="0" max="100" value="100" style="width:4.5em"></label>
      <button type="button" onclick="run('audio rx '+rxPct.value)">Set RX</button>
    </div>
    <div class="row">
      <label>TX % <input id="txPct" type="number" min="0" max="100" value="50" style="width:4.5em"></label>
      <button type="button" onclick="run('audio tx '+txPct.value)">Set TX</button>
      <button type="button" onclick="run('audio tx 0')">Mute TX</button>
    </div>
  </div>

  <div class="card">
    <strong>TCI Server</strong>
    <div class="row">
      <label>Port <input id="tciPort" type="number" min="1" max="65535" value="50001" style="width:5.5em"></label>
      <button type="button" onclick="run('tci port '+tciPort.value)">Set Port</button>
      <button type="button" onclick="run('tci port default')">Default</button>
    </div>
    <div class="row">
      <button type="button" class="warn" onclick="run('tci disconnect')">Disconnect Client</button>
    </div>
  </div>

  <div class="card">
    <strong>Wi-Fi TX Power &amp; AP</strong>
    <div class="row">
      <label>dBm <input id="txPwr" type="number" min="2" max="20" value="14" style="width:4.2em"></label>
      <button type="button" onclick="run('wifi txpower '+txPwr.value)">Pin</button>
      <button type="button" onclick="run('wifi txpower auto')">Auto</button>
    </div>
    <div class="row">
      <input id="bssid" placeholder="aa:bb:cc:dd:ee:ff" style="width:11em">
      <button type="button" onclick="run('wifi bssid '+bssid.value)">Pin AP</button>
      <button type="button" onclick="run('wifi bssid auto')">Auto</button>
    </div>
  </div>

  <div class="card">
    <strong>Network &amp; System</strong>
    <div class="row">
      <input id="ipCfg" placeholder="192.168.2.49 [mask] [gw]" style="width:13em">
      <button type="button" onclick="run('wifi ip '+ipCfg.value)">Static IP</button>
      <button type="button" onclick="run('wifi ip dhcp')">DHCP</button>
    </div>
    <div class="row">
      <select id="logLvl">
        <option value="info">log info</option>
        <option value="tci">log tci</option>
        <option value="warn">log warn</option>
        <option value="error">log error</option>
        <option value="off">log off</option>
      </select>
      <button type="button" onclick="run('log '+logLvl.value)">Set Log</button>
      <button type="button" class="warn" onclick="if(confirm('Reboot DigiBridge?'))run('reboot')">Reboot</button>
    </div>
  </div>
</div>

<h2>Console Command</h2>
<div class="row">
  <button type="button" onclick="run('status')">Status</button>
  <button type="button" onclick="run('proto')">Proto</button>
  <button type="button" onclick="run('rig')">Rig</button>
  <button type="button" onclick="run('icom')">Icom LAN</button>
  <button type="button" onclick="run('tci')">TCI</button>
  <button type="button" onclick="run('wifi')">Wi-Fi</button>
  <button type="button" onclick="run('audio')">Audio</button>
  <button type="button" onclick="run('log')">Log Level</button>
  <button type="button" onclick="run('help')">Help</button>
</div>
<form id="cmdForm" class="row">
  <input id="cmdInput" placeholder="help | status | proto | rig | icom | tci | wifi | audio" style="flex:1;min-width:14em">
  <button type="submit">Send</button>
</form>
<pre id="cmdOut"></pre>

<script>
const statusEl = document.getElementById('status');
const outEl = document.getElementById('cmdOut');
const cmdInput = document.getElementById('cmdInput');
const protoSel = document.getElementById('protoSel');
const rigSel = document.getElementById('rigSel');

async function refreshStatus() {
  try {
    const r = await fetch('/status');
    const txt = await r.text();
    statusEl.textContent = txt;
    const m = txt.match(/Protocol:\s*(\w+);\s*Rig:\s*(\w+)/);
    if (m) {
      if (document.activeElement !== protoSel) protoSel.value = m[1];
      if (document.activeElement !== rigSel) rigSel.value = m[2];
    }
  } catch (e) {
    statusEl.textContent = 'No response from DigiBridge';
  }
}

async function run(cmd) {
  const trimmed = (cmd || '').trim();
  if (!trimmed) return;
  outEl.textContent = '> ' + trimmed + '\n...';
  try {
    const r = await fetch('/cmd', {
      method: 'POST',
      headers: {'Content-Type': 'text/plain'},
      body: trimmed
    });
    outEl.textContent = '> ' + trimmed + '\n' + await r.text();
  } catch (e) {
    outEl.textContent = '> ' + trimmed + '\nRequest failed (device may be rebooting or changing IP/port).';
  }
  refreshStatus();
}

document.getElementById('cmdForm').onsubmit = e => {
  e.preventDefault();
  const v = cmdInput.value;
  cmdInput.value = '';
  run(v);
};

refreshStatus();
setInterval(refreshStatus, 3000);
</script>
</body>
</html>
)html";

static std::string decode_form_cmd(const char *body, size_t len)
{
    // Support both raw text ("status") and form-urlencoded ("c=status").
    if (len >= 2 && body[0] == 'c' && body[1] == '=') {
        std::string out;
        out.reserve(len);
        for (size_t i = 2; i < len; ++i) {
            if (body[i] == '+') {
                out.push_back(' ');
            } else if (body[i] == '%' && i + 2 < len &&
                       std::isxdigit(static_cast<unsigned char>(body[i + 1])) &&
                       std::isxdigit(static_cast<unsigned char>(body[i + 2]))) {
                auto hex = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    return ch - 'A' + 10;
                };
                out.push_back(static_cast<char>((hex(body[i + 1]) << 4) | hex(body[i + 2])));
                i += 2;
            } else {
                out.push_back(body[i]);
            }
        }
        return out;
    }
    return std::string(body, len);
}

static esp_err_t handle_index(httpd_req_t *req)
{
    if (!check_web_auth(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kIndexHtml, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    if (!check_web_auth(req)) {
        return ESP_OK;
    }
    char reply[2048] = {};
    tci_console_exec("status", reply, sizeof(reply));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_cmd(httpd_req_t *req)
{
    if (!check_web_auth(req)) {
        return ESP_OK;
    }
    if (req->content_len <= 0 || req->content_len > 160) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, "Command empty or too long (max 160 bytes).\n",
                               HTTPD_RESP_USE_STRLEN);
    }
    char body[161] = {};
    int received = 0;
    while (received < req->content_len) {
        const int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';
    const std::string cmd = decode_form_cmd(body, static_cast<size_t>(received));

    char reply[2048] = {};
    tci_console_exec(cmd.c_str(), reply, sizeof(reply));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
}

esp_err_t start_web_ui()
{
    load_web_auth_from_nvs();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_DIGIBRIDGE_WEB_PORT;
    config.ctrl_port = 32769;
    config.task_priority = 3;
    config.stack_size = 5120;
    config.max_open_sockets = 3;
    config.max_uri_handlers = 4;
    config.lru_purge_enable = true;

    httpd_handle_t handle = nullptr;
    esp_err_t err = httpd_start(&handle, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Web UI start failed on port %u: %s",
                 static_cast<unsigned>(CONFIG_DIGIBRIDGE_WEB_PORT), esp_err_to_name(err));
        return err;
    }

    httpd_uri_t index_uri = {};
    index_uri.uri = "/";
    index_uri.method = HTTP_GET;
    index_uri.handler = handle_index;

    httpd_uri_t status_uri = {};
    status_uri.uri = "/status";
    status_uri.method = HTTP_GET;
    status_uri.handler = handle_status;

    httpd_uri_t cmd_uri = {};
    cmd_uri.uri = "/cmd";
    cmd_uri.method = HTTP_POST;
    cmd_uri.handler = handle_cmd;
    ESP_ERROR_CHECK(httpd_register_uri_handler(handle, &index_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(handle, &status_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(handle, &cmd_uri));
    ESP_LOGI(TAG, "Web UI listening on HTTP port %u (trusted LAN only)",
             static_cast<unsigned>(CONFIG_DIGIBRIDGE_WEB_PORT));
    return ESP_OK;
}

#else

#include "web_ui.h"

esp_err_t start_web_ui()
{
    return ESP_OK;
}

bool web_ui_auth_configured()
{
    return false;
}

bool web_ui_auth_username(char *out, size_t out_size)
{
    if (out && out_size > 0) {
        out[0] = '\0';
    }
    return false;
}

esp_err_t web_ui_set_auth(const char *, const char *)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t web_ui_clear_auth()
{
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
