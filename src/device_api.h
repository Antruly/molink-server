#pragma once

#include <webapp/uvcpp_web_app.h>

namespace molink {

class server_runtime;

void register_device_routes(uvcpp::uvcpp_web_app& app, server_runtime& runtime);

/// 反向隧道（目录中继）：设备侧 `/v1/tunnel`、观看侧 `/v1/tunnel/view`
/// 与页面后续资源的转发。路由注册顺序有要求 —— 必须在 `register_device_routes`
/// 之后调用，让 `/v1/` 的公共中间件先跑；它自己注册的 `/v1/tunnel*` 路由
/// 走的是同一套中间件。
void register_tunnel_routes(uvcpp::uvcpp_web_app& app, server_runtime& runtime);

}  // namespace molink
