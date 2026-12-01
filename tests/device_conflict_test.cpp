// One id may only be online from one address at a time.
//
// The directory stores the address a device registered from and refuses to
// refresh it from a second address while the record is still online. A copied
// config directory (which carries `server.json` with the id and token) then
// cannot run two machines under one id, and cannot silently steal the record
// from the real device. A device that only changed its public egress (mobile,
// dual-stack, NAT rebind) reports the same LAN address and keeps working.
//
// Each case drives the real HTTP surface with `X-Forwarded-For` from a
// trusted loopback proxy, so the source address the server sees is under test
// control and the identity rule is exercised exactly as in production.
#include <cstdio>
#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>
#include <web/uvcpp_http_client.h>

#include "config.h"
#include "db/records.h"
#include "db/repositories.h"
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
  std::string body;
};

http_result http_post_json(int port, const std::string& target,
                           const std::string& payload,
                           const std::string& forwarded_for) {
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
  if (!forwarded_for.empty()) req.set_header("X-Forwarded-For", forwarded_for);
  uvcpp::uvcpp_http_response resp;
  if (client.send_wait_plain(req, resp, 5000) != 0) {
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
    if (!runtime.initialize(error) || !runtime.start(error)) {
      std::fprintf(stderr, "server start: %s\n", error.c_str());
      return false;
    }
    port = runtime.device_app().bound_port();
    return port > 0;
  }

  /// The loopback peer must be trusted for X-Forwarded-For to decide the
  /// address, which is how each case below impersonates a different machine.
  bool trust_loopback_proxy() {
    uvcpp::uvcpp_db_client* client = runtime.db().acquire();
    if (client == nullptr) return false;
    json security = json::parse(default_security_settings_json());
    security["trusted_proxies"] = json::array({"127.0.0.1"});
    std::string error;
    const bool saved = runtime.settings().save_security(
        *client, runtime.db().dialect(), runtime.settings_repository_ref(),
        security.dump(), error);
    if (!saved) std::fprintf(stderr, "save_security: %s\n", error.c_str());
    runtime.db().release(client);
    return saved;
  }
};

json heartbeat_body(const std::string& id, const std::string& token,
                    const std::string& address, int port = 28418) {
  json body;
  body["id"] = id;
  body["token"] = token;
  body["port"] = port;
  body["version"] = "0.12.50";
  if (!address.empty()) body["address"] = address;
  return body;
}

/// Reads the stored record so a case can assert what the server actually kept.
bool load_record(test_server& server, const std::string& id,
                 device_record& out) {
  uvcpp::uvcpp_db_client* client = server.runtime.db().acquire();
  if (client == nullptr) return false;
  std::string error;
  const bool ok = server.runtime.devices().find(
      *client, server.runtime.db().dialect(), id, out, error);
  if (!ok) std::fprintf(stderr, "find: %s\n", error.c_str());
  server.runtime.db().release(client);
  return ok;
}

/// Registers from 10.0.0.7 claiming LAN 192.168.1.10.
bool register_device(test_server& server, std::string& id,
                     std::string& token) {
  json register_body;
  register_body["name"] = "Conflict Test";
  register_body["port"] = 28418;
  register_body["version"] = "0.12.50";
  register_body["address"] = "192.168.1.10";
  const http_result created =
      http_post_json(server.port, "/v1/devices/register",
                     register_body.dump(), "10.0.0.7");
  if (created.status != 200) {
    std::fprintf(stderr, "register %d: %s\n", created.status,
                 created.body.c_str());
    return false;
  }
  const json body = json::parse(created.body, nullptr, false);
  if (!body.is_object() || !body.contains("device_id") ||
      !body.contains("token")) {
    return false;
  }
  id = body["device_id"].get<std::string>();
  token = body["token"].get<std::string>();
  return true;
}

/// 1: a second address with a different LAN address is refused while online.
int case_conflict() {
  test_server server(make_data_dir("molink-server-conflict-basic").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;
  expect(server.trust_loopback_proxy(), "trusted proxy saved");

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers");

  const http_result same =
      http_post_json(server.port, "/v1/devices/heartbeat",
                     heartbeat_body(id, token, "192.168.1.10").dump(),
                     "10.0.0.7");
  expect(same.status == 200, "same address heartbeat is accepted");

  const http_result stolen =
      http_post_json(server.port, "/v1/devices/heartbeat",
                     heartbeat_body(id, token, "192.168.1.99").dump(),
                     "10.0.0.8");
  expect(stolen.status == 409, "other address is refused with 409");
  const json body = json::parse(stolen.body, nullptr, false);
  expect(body.is_object() && body.value("code", "") == "device_conflict",
         "code is device_conflict");

  // The refused heartbeat must not have moved the record.
  device_record record;
  expect(load_record(server, id, record), "record is readable");
  expect(record.peer_ip == "10.0.0.7",
         "record still points at the original address");
  expect(record.address == "192.168.1.10",
         "record still carries the original LAN address");
  return failures == 0 ? 0 : 1;
}

/// 2: a different public address with the same LAN address is the same device.
int case_egress_change() {
  test_server server(make_data_dir("molink-server-conflict-egress").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;
  expect(server.trust_loopback_proxy(), "trusted proxy saved");

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers");

  const http_result moved =
      http_post_json(server.port, "/v1/devices/heartbeat",
                     heartbeat_body(id, token, "192.168.1.10", 28419).dump(),
                     "10.0.0.9");
  expect(moved.status == 200, "egress change with same LAN address is accepted");

  device_record record;
  expect(load_record(server, id, record), "record is readable");
  expect(record.peer_ip == "10.0.0.9", "record follows the new egress");
  expect(record.port == 28419, "record follows the new port");
  return failures == 0 ? 0 : 1;
}

/// 3: no LAN address on either side still means one id, one address.
int case_no_lan_address() {
  test_server server(make_data_dir("molink-server-conflict-nolan").string());
  expect(server.start(), "server starts");
  if (failures != 0) return 1;
  expect(server.trust_loopback_proxy(), "trusted proxy saved");

  std::string id;
  std::string token;
  expect(register_device(server, id, token), "device registers");

  const http_result stolen =
      http_post_json(server.port, "/v1/devices/heartbeat",
                     heartbeat_body(id, token, "").dump(), "10.0.0.8");
  expect(stolen.status == 409,
         "unknown LAN address from another source is refused");
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string which = argc > 1 ? argv[1] : "all";
  if (which == "conflict" || which == "all") case_conflict();
  if (failures != 0) return 1;
  if (which == "egress" || which == "all") case_egress_change();
  if (failures != 0) return 1;
  if (which == "no-lan" || which == "all") case_no_lan_address();
  if (failures != 0) return 1;
  std::printf("ok: device conflict (%s)\n", which.c_str());
  return 0;
}
