#include "device_api.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <webapp/uvcpp_web_ws.h>

#include "http_common.h"
#include "logging.h"
#include "runtime.h"
#include "tunnel.h"
#include "util.h"

namespace molink {
namespace {

using nlohmann::json;

/// 观看侧（HTTP）在隧道上的一条链路。
///
/// 目录把主机回灌的原始响应字节攒起来；主机发 CLOSE（响应完整）或隧道断开
/// （可能半截）时，把结果原样交给响应的收尾回调。收尾回调只跑一次。
class http_tunnel_link final : public relay_link {
 public:
  using finish_fn = std::function<void(bool complete, std::string bytes)>;

  explicit http_tunnel_link(finish_fn finish) : finish_(std::move(finish)) {}

  void send_data(const char* data, std::size_t len, bool /*text*/,
                 std::function<void(int)> done) override {
    if (done_ || (data == nullptr && len > 0)) {
      if (done) done(-1);
      return;
    }
    if (len > 0) {
      if (buffer_.size() + len > kMaxResponseBytes) {
        fail("response too large");
        if (done) done(-1);
        return;
      }
      buffer_.append(data, len);
    }
    if (done) done(0);
  }

  void send_notice(const std::string&) override {}

  void close_link(const std::string& reason) override {
    finish(reason == "stream closed");
  }

  /// 隧道彻底断开（设备掉线）时由 hub 的关闭链触发；视作不完整响应。
  void abort() { finish(false); }

 private:
  void finish(bool complete) {
    if (done_) return;
    done_ = true;
    finish_fn fn = std::move(finish_);
    finish_ = nullptr;
    if (fn) fn(complete, std::move(buffer_));
  }

  void fail(const std::string& reason) {
    (void)reason;
    finish(false);
  }

  static constexpr std::size_t kMaxResponseBytes = 64u * 1024u * 1024u;

  finish_fn finish_;
  std::string buffer_;
  bool done_ = false;
};

/// 设备隧道的 WS 链路：隧道帧一律走二进制消息。
class device_ws_link final : public relay_link {
 public:
  explicit device_ws_link(uvcpp::uvcpp_ws_connection* conn) : conn_(conn) {}
  void send_data(const char* data, std::size_t len, bool /*text*/,
                 std::function<void(int)> done) override {
    if (conn_ == nullptr) {
      if (done) done(-1);
      return;
    }
    conn_->send_binary(data, len, std::move(done));
  }
  void send_notice(const std::string&) override {}
  void close_link(const std::string& reason) override {
    if (conn_ != nullptr) conn_->close(uvcpp::ws_close_code::NORMAL, reason);
  }
  void detach() { conn_ = nullptr; }

 private:
  uvcpp::uvcpp_ws_connection* conn_;
};

/// 观看侧 WS 链路。
class viewer_ws_link final : public relay_link {
 public:
  explicit viewer_ws_link(uvcpp::uvcpp_ws_connection* conn) : conn_(conn) {}
  void send_data(const char* data, std::size_t len, bool text,
                 std::function<void(int)> done) override {
    if (conn_ == nullptr) {
      if (done) done(-1);
      return;
    }
    if (text) {
      conn_->send_text(data, len, std::move(done));
    } else {
      conn_->send_binary(data, len, std::move(done));
    }
  }
  void send_notice(const std::string&) override {}
  void close_link(const std::string& reason) override {
    if (conn_ != nullptr) conn_->close(uvcpp::ws_close_code::NORMAL, reason);
  }
  void detach() { conn_ = nullptr; }

 private:
  uvcpp::uvcpp_ws_connection* conn_;
};

std::string normalize_id(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (c == '-' || c == '_' || c == ' ') continue;
    if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

std::string query_value(const uvcpp::uvcpp_web_request& request,
                        const char* name) {
  const std::string* value = request.query(name);
  return value == nullptr ? std::string() : trim(*value);
}

/// 观看侧的 device id：优先 `molink_tunnel` cookie（页面加载时种下），其次
/// `?device=`。
std::string viewer_device_id(const uvcpp::uvcpp_web_request& request) {
  const std::string* cookie = request.cookie("molink_tunnel");
  if (cookie != nullptr) {
    const std::string id = normalize_id(*cookie);
    if (!id.empty()) return id;
  }
  return normalize_id(query_value(request, "device"));
}

/// 原样保留观看侧查询串里除 `device` 以外的部分。
std::string viewer_query(const uvcpp::uvcpp_web_request& request) {
  std::string out;
  for (const auto& item : request.query_params()) {
    if (item.first == "device") continue;
    if (!out.empty()) out.push_back('&');
    out += item.first;
    if (!item.second.empty()) {
      out.push_back('=');
      out += item.second;
    }
  }
  return out;
}

/// 观看侧请求目标去掉 `/v1/tunnel/view` 前缀后的主机路径。空路径回落 `/`。
std::string host_path_of(const std::string& path) {
  static const std::string kPrefix = "/v1/tunnel/view";
  if (path.size() > kPrefix.size() &&
      path.compare(0, kPrefix.size(), kPrefix) == 0) {
    std::string rest = path.substr(kPrefix.size());
    if (rest.empty()) return "/";
    if (rest[0] != '/') rest.insert(rest.begin(), '/');
    return rest;
  }
  return "/";
}

const char* method_text(uvcpp::http_method method) {
  using uvcpp::http_method;
  switch (method) {
    case http_method::HTTP_HEAD:
      return "HEAD";
    case http_method::HTTP_POST:
      return "POST";
    case http_method::HTTP_PUT:
      return "PUT";
    case http_method::HTTP_DELETE:
      return "DELETE";
    case http_method::HTTP_PATCH:
      return "PATCH";
    case http_method::HTTP_OPTIONS:
      return "OPTIONS";
    default:
      return "GET";
  }
}

/// 把观看侧请求序列化成主机侧可以原样消化的 HTTP/1.1 报文。`Host` 留空端口，
/// 主机侧在转发前把它改成自己的 web 端口。
std::string serialize_viewer_request(const uvcpp::uvcpp_web_request& request,
                                     const std::string& target) {
  std::string out;
  out.reserve(256 + request.body_size());
  out += method_text(request.method());
  out += ' ';
  out += target;
  out += " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
  static const char* kForward[] = {
      "Accept",         "Accept-Language", "Content-Type", "Content-Length",
      "Cookie",         "Range",           "User-Agent",   "If-None-Match",
      "If-Modified-Since", "Origin",       "Referer",      "X-MoLink-Client",
  };
  for (const char* name : kForward) {
    const std::string value = request.header(name, "");
    if (!value.empty()) {
      out += name;
      out += ": ";
      out += value;
      out += "\r\n";
    }
  }
  out += "\r\n";
  if (request.body_size() > 0 && request.body_data() != nullptr) {
    out.append(request.body_data(), request.body_size());
  }
  return out;
}

/// 把主机的原始 HTTP 响应落到观看侧响应上。返回 false 表示状态行/头部无法
/// 解析，调用方应回 502。
bool apply_host_response(uvcpp::uvcpp_web_response& response,
                         const std::string& raw) {
  const std::size_t line_end = raw.find("\r\n");
  if (line_end == std::string::npos) return false;
  const std::string status_line = raw.substr(0, line_end);
  const std::size_t first_space = status_line.find(' ');
  if (first_space == std::string::npos) return false;
  const int status =
      static_cast<int>(std::strtol(status_line.c_str() + first_space + 1,
                                   nullptr, 10));
  if (status < 100 || status > 599) return false;

  const std::size_t head_end = raw.find("\r\n\r\n");
  std::size_t pos = line_end + 2;
  while (head_end != std::string::npos && pos < head_end) {
    const std::size_t next = raw.find("\r\n", pos);
    if (next == std::string::npos || next > head_end) break;
    const std::string line = raw.substr(pos, next - pos);
    pos = next + 2;
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string name = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    std::size_t start = 0;
    while (start < value.size() &&
           (value[start] == ' ' || value[start] == '\t')) {
      ++start;
    }
    value.erase(0, start);
    const std::string lower = lowercase_ascii(name);
    // 这些头属于本段连接，不能跟着主机那一段一起转发。
    if (lower == "content-length" || lower == "transfer-encoding" ||
        lower == "connection" || lower == "keep-alive" ||
        lower == "date" || lower == "server") {
      continue;
    }
    if (lower == "set-cookie") {
      response.add_header("Set-Cookie", value);
    } else {
      response.set_header(name, value);
    }
  }
  response.status(status);
  if (status == 204 || status == 304) {
    response.end();
    return true;
  }
  if (head_end != std::string::npos && head_end + 4 < raw.size()) {
    response.body(raw.data() + head_end + 4, raw.size() - head_end - 4);
  }
  response.end();
  return true;
}

void send_tunnel_error(uvcpp::uvcpp_web_response& response, int status,
                       const char* code, const char* message) {
  response.status(status);
  response.set_header("Content-Type", "text/plain; charset=utf-8");
  response.set_header("Cache-Control", "no-store");
  response.text(std::string(message) + "\n[code=" + code + "]\n");
  response.end();
}

uint64_t epoch_ms() { return molink::epoch_ms(); }

}  // namespace

void register_tunnel_routes(uvcpp::uvcpp_web_app& app, server_runtime& runtime) {
  // ---- Device side: the long-lived reverse tunnel ------------------------
  app.websocket(
      "/v1/tunnel",
      [&runtime](uvcpp::uvcpp_web_ws_request& request) {
        uvcpp::uvcpp_ws_connection* conn = request.connection();
        if (conn == nullptr) return;
        const std::string device_id =
            normalize_id(query_value(request.request(), "device"));
        const std::string token = [&]() -> std::string {
          const std::string header = request.header("Authorization", "");
          const std::string prefix = "Bearer ";
          if (header.size() > prefix.size() &&
              lowercase_ascii(header.substr(0, prefix.size())) == "bearer") {
            return trim(header.substr(prefix.size()));
          }
          // libuvcpp 的 WS 客户端不能自定义握手头，原生客户端因此把令牌放在
          // 查询串里；头仍然优先。
          return trim(query_value(request.request(), "token"));
        }();
        if (device_id.empty() || token.empty()) {
          conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                      "device and token are required");
          return;
        }
        conn->set_max_message_size(tunnel_hub::kMaxFramePayload * 2);
        auto link = std::make_shared<device_ws_link>(conn);
        auto pending = std::make_shared<std::vector<std::string>>();
        auto attached = std::make_shared<bool>(false);
        auto closed = std::make_shared<bool>(false);
        auto viewer_ip = std::make_shared<std::string>(request.peer_ip());

        conn->on_binary([&runtime, link, attached, pending](
                            const std::uint8_t* data, std::size_t len) {
          if (!*attached) {
            if (pending->size() < 64) {
              pending->emplace_back(reinterpret_cast<const char*>(data), len);
            }
            return;
          }
          runtime.tunnel().forward_to_viewer(
              link.get(), reinterpret_cast<const char*>(data), len);
        });
        conn->on_text([&runtime, link, attached, pending](
                          const std::string& text) {
          if (!*attached) {
            if (pending->size() < 64) pending->push_back(text);
            return;
          }
          runtime.tunnel().forward_to_viewer(link.get(), text.data(),
                                             text.size());
        });
        conn->on_close([&runtime, link, attached, closed](
                           uvcpp::ws_close_code, const std::string&) {
          if (*closed) return;
          *closed = true;
          if (*attached) {
            std::string id;
            bool current = false;
            runtime.tunnel().detach_device(link.get(), id, current);
            if (current && !id.empty()) {
              log_info("tunnel closed device=%s reason=disconnected",
                       id.c_str());
            }
          }
          link->detach();
        });

        struct auth_state {
          bool found = false;
        };
        auto state = std::make_shared<auth_state>();
        const std::string token_hash = sha256_hex(token);
        runtime.executor().read(
            runtime.device_app().loop(),
            [&runtime, device_id, token_hash,
             state](uvcpp::uvcpp_db_client& client, std::string& error) {
              device_record record;
              if (!runtime.devices().find_authorized(
                      client, runtime.db().dialect(), device_id, token_hash,
                      record, state->found, error)) {
                return false;
              }
              return true;
            },
            [&runtime, device_id, link, attached, pending, closed, viewer_ip,
             state](bool ok, const std::string& error) {
              if (!ok || !state->found) {
                log_warn("tunnel auth rejected device=%s: %s",
                         device_id.c_str(),
                         ok ? "invalid token" : error.c_str());
                link->close_link("invalid device token");
                return;
              }
              if (*closed) return;
              relay_link* replaced = nullptr;
              std::string attach_error;
              if (!runtime.tunnel().attach_device(link.get(), device_id,
                                                  attach_error, &replaced)) {
                link->close_link(attach_error);
                return;
              }
              if (replaced != nullptr) replaced->close_link("tunnel replaced");
              *attached = true;
              log_info("tunnel opened device=%s viewer=%s", device_id.c_str(),
                       viewer_ip->c_str());
              for (const std::string& frame : *pending) {
                runtime.tunnel().forward_to_viewer(link.get(), frame.data(),
                                                   frame.size());
              }
              pending->clear();
            });
      });

  // ---- Viewer side: WebSocket streams ------------------------------------
  auto viewer_ws = [&runtime](uvcpp::uvcpp_web_ws_request& request) {
    uvcpp::uvcpp_ws_connection* conn = request.connection();
    if (conn == nullptr) return;
    const uvcpp::uvcpp_web_request& http = request.request();
    const std::string device_id = viewer_device_id(http);
    if (device_id.empty()) {
      conn->close(uvcpp::ws_close_code::POLICY_VIOLATION, "device is required");
      return;
    }
    const std::string target = host_path_of(request.path());
    auto link = std::make_shared<viewer_ws_link>(conn);
    std::string error;
    if (!runtime.tunnel().open_viewer(link, device_id, target, true,
                                      error)) {
      conn->close(
          error == "too_many_viewers" ? uvcpp::ws_close_code::POLICY_VIOLATION
                                      : uvcpp::ws_close_code::NORMAL,
          error);
      return;
    }
    auto closed = std::make_shared<bool>(false);
    auto on_gone = [&runtime, link, closed]() {
      if (*closed) return;
      *closed = true;
      runtime.tunnel().close_viewer(link.get());
      link->detach();
    };
    conn->on_text([&runtime, link](const std::string& text) {
      runtime.tunnel().forward_to_device(link.get(), text.data(), text.size(),
                                         false);
    });
    conn->on_binary([&runtime, link](const std::uint8_t* data, std::size_t len) {
      runtime.tunnel().forward_to_device(
          link.get(), reinterpret_cast<const char*>(data), len, true);
    });
    conn->on_close([on_gone](uvcpp::ws_close_code, const std::string&) {
      on_gone();
    });
  };
  app.websocket("/v1/tunnel/view", viewer_ws);
  app.websocket("/v1/tunnel/view/*path", viewer_ws);
  // 页面里的 WebSocket（`/ws/session`、`/ws/terminal` 等）与本机页面同源；
  // 首屏加载种下 `molink_tunnel` cookie 之后，它们都从这里转给主机。
  app.websocket(
      "/*path",
      [&runtime, viewer_ws](uvcpp::uvcpp_web_ws_request& request) {
        uvcpp::uvcpp_ws_connection* conn = request.connection();
        if (conn == nullptr) return;
        if (request.request().cookie("molink_tunnel") == nullptr ||
            request.path().compare(0, 4, "/v1/") == 0) {
          conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                      "unknown websocket");
          return;
        }
        viewer_ws(request);
      });

  // ---- Viewer side: an HTTP page/asset/API request -----------------------
  auto viewer_http = [&runtime](uvcpp::uvcpp_web_request& request,
                                uvcpp::uvcpp_web_response& response,
                                uvcpp::uvcpp_web_next next) {
    const std::string device_id = viewer_device_id(request);
    if (device_id.empty()) {
      send_tunnel_error(response, 400, "bad_request", "device is required");
      next();
      return;
    }
    const std::string target = host_path_of(request.path());
    const bool seed_cookie = request.path() == "/v1/tunnel/view" ||
                             request.path() == "/v1/tunnel/view/";
    if (seed_cookie) {
      // 首屏请求决定后续资源与 WS 走哪台主机；Secure 跟着观看页的 scheme 走。
      const bool secure =
          request_is_https(request, runtime.device_tls(), true);
      response.set_cookie("molink_tunnel", device_id, "/", -1, true, secure,
                          "Lax");
    }
    const std::string request_bytes =
        serialize_viewer_request(request, target);
    auto held_next = std::make_shared<uvcpp::uvcpp_web_next>(next);
    auto viewer = std::make_shared<http_tunnel_link>(
        [&response, held_next](bool complete, std::string bytes) {
          if (!complete || !apply_host_response(response, bytes)) {
            if (!response.ended()) {
              send_tunnel_error(response, 502, "tunnel_failed",
                                "the host did not answer");
            }
          }
          if (*held_next) (*held_next)();
        });
    std::string error;
    if (!runtime.tunnel().open_viewer(viewer, device_id, target, false,
                                      error)) {
      if (error == "too_many_viewers") {
        send_tunnel_error(response, 429, "too_many_viewers",
                          "too many viewers for this host");
      } else {
        send_tunnel_error(response, 404, "tunnel_offline",
                          "the host is offline");
      }
      next();
      return;
    }
    runtime.tunnel().forward_to_device(viewer.get(), request_bytes.data(),
                                       request_bytes.size(), false);
    // 如果生成响应之前链路就关了（看门狗/立即失败），收尾回调已经放行 next。
  };
  app.get("/v1/tunnel/view", viewer_http);
  app.get("/v1/tunnel/view/*path", viewer_http);

  // 其余带 cookie 的普通请求（页面资源、/api/*）：原样转发给主机。
  app.use([&runtime](uvcpp::uvcpp_web_request& request,
                     uvcpp::uvcpp_web_response& response,
                     uvcpp::uvcpp_web_next next) {
    if (request.cookie("molink_tunnel") == nullptr) {
      next();
      return;
    }
    const std::string path = request.path();
    if (path.compare(0, 4, "/v1/") == 0 || path == "/healthz" ||
        path == "/api/health") {
      next();
      return;
    }
    const std::string device_id = viewer_device_id(request);
    if (device_id.empty()) {
      next();
      return;
    }
    std::string target = path;
    const std::string query = viewer_query(request);
    if (!query.empty()) target += "?" + query;

    const std::string request_bytes =
        serialize_viewer_request(request, target);
    auto held_next = std::make_shared<uvcpp::uvcpp_web_next>(next);
    auto viewer = std::make_shared<http_tunnel_link>(
        [&response, held_next](bool complete, std::string bytes) {
          if (!complete || !apply_host_response(response, bytes)) {
            if (!response.ended()) {
              send_tunnel_error(response, 502, "tunnel_failed",
                                "the host did not answer");
            }
          }
          if (*held_next) (*held_next)();
        });
    std::string error;
    if (!runtime.tunnel().open_viewer(viewer, device_id, target, false,
                                      error)) {
      if (error == "too_many_viewers") {
        send_tunnel_error(response, 429, "too_many_viewers",
                          "too many viewers for this host");
      } else {
        send_tunnel_error(response, 404, "tunnel_offline",
                          "the host is offline");
      }
      next();
      return;
    }
    runtime.tunnel().forward_to_device(viewer.get(), request_bytes.data(),
                                       request_bytes.size(), false);
  });
}

}  // namespace molink
