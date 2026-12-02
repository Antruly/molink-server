#include <cstdio>
#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>
#include <web/uvcpp_http_client.h>

#include "config.h"
#include "runtime.h"
#include "settings.h"
#include "util.h"

namespace {

using nlohmann::json;
using namespace molink;

int failures = 0;

void expect(bool condition, const char* message) {
  if (condition) return;
  std::fprintf(stderr, "FAIL: %s\n", message);
  ++failures;
}

struct http_result {
  int status = 0;
  std::string retry_after;
  std::string body;
};

http_result http_get(int port, const std::string& target,
                     const std::string& forwarded_for = std::string()) {
  http_result out;
  uvcpp::uvcpp_http_client client;
  client.set_keep_alive(false);
  if (client.connect_wait("127.0.0.1", port, 5000) != 0) {
    out.status = -1;
    return out;
  }
  uvcpp::uvcpp_http_request req = uvcpp::uvcpp_http_request::make_get(target);
  req.set_header("Host", "127.0.0.1");
  if (!forwarded_for.empty()) {
    req.set_header("X-Forwarded-For", forwarded_for);
  }
  uvcpp::uvcpp_http_response resp;
  const int rc = client.send_wait_plain(req, resp, 5000);
  if (rc != 0) {
    out.status = -1;
    return out;
  }
  out.status = static_cast<int>(resp.status_code);
  out.retry_after = resp.get_header("Retry-After");
  out.body = resp.body.to_string();
  return out;
}

http_result http_post_json(int port, const std::string& target,
                           const std::string& payload) {
  http_result out;
  uvcpp::uvcpp_http_client client;
  client.set_keep_alive(false);
  if (client.connect_wait("127.0.0.1", port, 5000) != 0) {
    out.status = -1;
    return out;
  }
  uvcpp::uvcpp_http_request req = uvcpp::uvcpp_http_request::make_post(
      target, payload.data(), payload.size(), "application/json");
  req.set_header("Host", "127.0.0.1");
  uvcpp::uvcpp_http_response resp;
  const int rc = client.send_wait_plain(req, resp, 5000);
  if (rc != 0) {
    out.status = -1;
    return out;
  }
  out.status = static_cast<int>(resp.status_code);
  out.body = resp.body.to_string();
  return out;
}

std::filesystem::path make_data_dir(const char* name) {
  std::error_code ec;
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path(ec) / name;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

/// A runtime bound to loopback on ephemeral ports, no TLS, no relay legs.
struct test_server {
  server_runtime runtime;
  int port = 0;

  explicit test_server(const std::string& data_dir)
      : runtime(make_config(data_dir)) {}

  static server_config make_config(const std::string& data_dir) {
    server_config config;
    config.data_dir = data_dir;
    config.database.driver = "sqlite";
    config.database.url = sqlite_url_for(data_dir);
    config.database.pool_min = 1;
    config.database.pool_max = 2;
    config.database.busy_timeout_ms = 2000;
    config.device.host = "127.0.0.1";
    config.device.port = 0;
    config.admin.host = "127.0.0.1";
    config.admin.port = 0;
    config.tls.enabled = false;
    config.device.tls_cert.clear();
    config.device.tls_key.clear();
    config.admin.tls_cert.clear();
    config.admin.tls_key.clear();
    config.relay.tcp_port = 0;
    config.relay.quic_port = 0;
    config.relay.udp_port = 0;
    config.relay.http3_port = 0;
    config.skip_legacy_import = true;
    config.log.level = "error";
    return config;
  }

  bool start() {
    std::string error;
    if (!runtime.initialize(error)) {
      std::fprintf(stderr, "initialize: %s\n", error.c_str());
      return false;
    }
    if (!runtime.start(error)) {
      std::fprintf(stderr, "start: %s\n", error.c_str());
      return false;
    }
    port = runtime.device_app().bound_port();
    return port > 0;
  }
};

/// Registers a device and sends one heartbeat from 127.0.0.1.
bool register_device(test_server& server, std::string& id, std::string& token,
                     const char* version = "0.12.49") {
  json register_body;
  register_body["name"] = "Public Test";
  register_body["port"] = 28418;
  register_body["version"] = version;
  const http_result created =
      http_post_json(server.port, "/v1/devices/register", register_body.dump());
  if (created.status != 200) {
    std::fprintf(stderr, "register status %d: %s\n", created.status,
                 created.body.c_str());
    return false;
  }
  const json body = json::parse(created.body, nullptr, false);
  if (!body.is_object() || !body.contains("device_id") ||
      !body.contains("token")) {
    std::fprintf(stderr, "register body: %s\n", created.body.c_str());
    return false;
  }
  id = body["device_id"].get<std::string>();
  token = body["token"].get<std::string>();

  json heartbeat_body;
  heartbeat_body["id"] = id;
  heartbeat_body["token"] = token;
  heartbeat_body["port"] = 28418;
  heartbeat_body["version"] = version;
  const http_result beat =
      http_post_json(server.port, "/v1/devices/heartbeat",
                     heartbeat_body.dump());
  if (beat.status != 200) {
    std::fprintf(stderr, "heartbeat status %d: %s\n", beat.status,
                 beat.body.c_str());
    return false;
  }
  return true;
}

/// 1: an online device resolves to the observed address and its port/version.
int case_hit() {
  test_server server(make_data_dir("molink-server-public-hit").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers and heartbeats");
  const http_result result =
      http_get(server.port, "/v1/devices/public?id=" + id);
  expect(result.status == 200, "lookup returns 200");
  const json body = json::parse(result.body, nullptr, false);
  expect(body.is_object(), "body is a JSON object");
  if (body.is_object()) {
    expect(body.value("type", "") == "device", "type is device");
    expect(body.value("id", "") == id, "id matches");
    expect(body.value("online", false), "online is true");
    expect(body.value("host", "") == "127.0.0.1",
           "host is the observed peer address");
    expect(body.value("port", 0) == 28418, "port matches");
    expect(body.value("version", "") == "0.12.49", "version matches");
  }
  return failures == 0 ? 0 : 1;
}

/// 2: the public body never leaks LAN address, display name or token.
int case_privacy() {
  test_server server(make_data_dir("molink-server-public-privacy").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers and heartbeats");
  const http_result result =
      http_get(server.port, "/v1/devices/public?id=" + id);
  expect(result.status == 200, "lookup returns 200");
  expect(result.body.find("address") == std::string::npos,
         "body does not contain the address key");
  expect(result.body.find("name") == std::string::npos,
         "body does not contain the name key");
  expect(result.body.find("token") == std::string::npos,
         "body does not contain the token key");
  const json body = json::parse(result.body, nullptr, false);
  if (body.is_object()) {
    expect(!body.contains("address"), "no address field");
    expect(!body.contains("name"), "no name field");
    expect(!body.contains("token"), "no token field");
  }
  return failures == 0 ? 0 : 1;
}

/// 3: an unknown id and an offline device share one 404 answer.
int case_missing() {
  test_server server(make_data_dir("molink-server-public-missing").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  const http_result result =
      http_get(server.port, "/v1/devices/public?id=ZZZZZZZZZ");
  expect(result.status == 404, "unknown id returns 404");
  const json body = json::parse(result.body, nullptr, false);
  if (body.is_object()) {
    expect(body.value("type", "") == "error", "type is error");
    expect(body.value("code", "") == "device_offline", "code is device_offline");
    expect(body.value("message", "") == "device not found or offline",
           "message is the shared one");
  }
  return failures == 0 ? 0 : 1;
}

/// 4: a device past the offline window is indistinguishable from a missing one.
int case_offline() {
  test_server server(make_data_dir("molink-server-public-offline").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers and heartbeats");
  uvcpp::uvcpp_db_client* client = server.runtime.db().acquire();
  expect(client != nullptr, "database connection acquired");
  if (client == nullptr) return 1;
  const auto status = client->execute(
      "UPDATE devices SET last_seen_ms = ? WHERE id = ?",
      uvcpp::uvcpp_db_params{
          static_cast<std::int64_t>(epoch_ms() - 3600u * 1000u), id});
  server.runtime.db().release(client);
  expect(uvcpp::uvcpp_db_ok(status), "device is moved outside the window");

  const http_result result =
      http_get(server.port, "/v1/devices/public?id=" + id);
  expect(result.status == 404, "offline device returns 404");
  const json body = json::parse(result.body, nullptr, false);
  if (body.is_object()) {
    expect(body.value("code", "") == "device_offline",
           "code is device_offline");
    expect(body.value("message", "") == "device not found or offline",
           "message is the shared one");
  }
  return failures == 0 ? 0 : 1;
}

/// 6: a server-level advertised hostname must never replace the observed peer
/// address. `public_url` describes how clients reach this directory; the port
/// in the lookup belongs to the device, so pairing it with the server's
/// hostname sends every client to a port the server does not listen on.
int case_public_url() {
  test_server server(make_data_dir("molink-server-public-url").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  {
    uvcpp::uvcpp_db_client* client = server.runtime.db().acquire();
    expect(client != nullptr, "database connection acquired");
    if (client == nullptr) return 1;
    json settings = json::parse(default_server_settings_json(), nullptr, false);
    expect(settings.is_object(), "default server settings parse");
    settings["public_url"] = "https://molink.example.test:28430";
    std::string error;
    const bool saved = server.runtime.settings().save_server(
        *client, server.runtime.db().dialect(),
        server.runtime.settings_repository_ref(), settings.dump(), error);
    server.runtime.db().release(client);
    expect(saved, "server settings with a public_url are saved");
    if (!saved) {
      std::fprintf(stderr, "save_server: %s\n", error.c_str());
      return 1;
    }
  }

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers and heartbeats");
  const http_result result =
      http_get(server.port, "/v1/devices/public?id=" + id);
  expect(result.status == 200, "lookup returns 200");
  const json body = json::parse(result.body, nullptr, false);
  expect(body.is_object(), "body is a JSON object");
  if (body.is_object()) {
    expect(body.value("host", "") == "127.0.0.1",
           "host stays the observed peer address, not public_url");
    expect(body.value("port", 0) == 28418,
           "port stays the device port");
  }
  return failures == 0 ? 0 : 1;
}

/// 7: 21 lookups from one source; the 21st is rejected with Retry-After.
int case_rate_limit() {
  test_server server(make_data_dir("molink-server-public-limit").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;

  // The loopback peer is a trusted proxy, so X-Forwarded-For gives this case
  // an address of its own and the public bucket starts empty.
  {
    uvcpp::uvcpp_db_client* client = server.runtime.db().acquire();
    expect(client != nullptr, "database connection acquired");
    if (client == nullptr) return 1;
    json security = json::parse(default_security_settings_json());
    security["trusted_proxies"] = json::array({"127.0.0.1"});
    std::string error;
    const bool saved = server.runtime.settings().save_security(
        *client, server.runtime.db().dialect(),
        server.runtime.settings_repository_ref(), security.dump(), error);
    server.runtime.db().release(client);
    expect(saved, "trusted-proxy setting is saved");
    if (!saved) {
      std::fprintf(stderr, "save_security: %s\n", error.c_str());
      return 1;
    }
  }

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers and heartbeats");

  const std::string target = "/v1/devices/public?id=" + id;
  int allowed = 0;
  int limited = 0;
  http_result last;
  for (int i = 0; i < 21; ++i) {
    last = http_get(server.port, target, "10.0.0.7");
    if (last.status == 200) {
      ++allowed;
    } else if (last.status == 429) {
      ++limited;
    }
  }
  expect(allowed == 20, "the first 20 lookups are allowed");
  expect(limited == 1, "exactly one lookup is rate limited");
  expect(last.status == 429, "the 21st lookup returns 429");
  const json body = json::parse(last.body, nullptr, false);
  if (body.is_object()) {
    expect(body.value("code", "") == "rate_limited", "code is rate_limited");
  }
  expect(!last.retry_after.empty(), "Retry-After is present");
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string name = argc > 1 ? argv[1] : "all";
  int result = 0;
  if (name == "hit" || name == "all") result |= case_hit();
  if (name == "privacy" || name == "all") result |= case_privacy();
  if (name == "missing" || name == "all") result |= case_missing();
  if (name == "offline" || name == "all") result |= case_offline();
  if (name == "public-url" || name == "all") result |= case_public_url();
  if (name == "rate-limit" || name == "all") result |= case_rate_limit();
  if (failures == 0) {
    std::printf("ok: public lookup (%s)\n", name.c_str());
    return 0;
  }
  std::printf("FAILED: public lookup (%s): %d check(s)\n", name.c_str(),
              failures);
  return 1;
}
