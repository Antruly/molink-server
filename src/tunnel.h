#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace molink {

class relay_link;

/// 目录中继（反向隧道）的配对中心。
///
/// 一台主机向目录建立一条 `WS /v1/tunnel` 长连接，隧道上承载的是**带极小
/// 分帧头的原始字节**：目录不解析 HTTP/WebSocket，只按流号把观看侧与主机侧
/// 配对。观看侧有两条入口（二者共用同一套流）：
///   * `GET /v1/tunnel/view`：一次 HTTP 请求/响应；目录把请求原样序列化成
///     HTTP/1.1 字节写进隧道，主机把它转发给本机 web 端口，响应字节回灌；
///   * `WS /v1/tunnel/view`：页面的 `/ws/session` 等 WebSocket，目录做帧的
///     转发，主机侧对 127.0.0.1 重新发一次 WS 握手。
///
/// 隧道帧（主机侧一条 WS 二进制消息 = 一帧）：
///   第 0 字节  类型      1=OPEN 2=DATA 3=CLOSE
///   第 1..4    流号      大端
///   第 5 字节  标志      bit0=1 表示 DATA 是 WebSocket 二进制消息；
///                       OPEN 时 bit0=1 表示这是个 WebSocket 流
///   其后       负载      OPEN=目标路径（含查询串），DATA=原始字节
///
/// 线程约定：全部方法都在设备 web 应用的 loop 线程上调用，内部另有一把
/// mutex 兜底（测试与将来跨线程的调用点）。
class tunnel_hub {
 public:
  /// 每台设备最多同时挂这么多观看流，超出的请求回 429。
  static constexpr std::size_t kMaxViewersPerDevice = 4;

  struct stats_snapshot {
    std::size_t devices = 0;   ///< 当前在线（已连接）的设备隧道数
    std::size_t viewers = 0;   ///< 当前打开的观看流总数
  };

  /// 登记设备隧道。同一 device_id 已有隧道时，旧隧道被顶掉（返回的
  /// `replaced` 为旧链路，调用方负责关闭它）。
  bool attach_device(relay_link* link, const std::string& device_id,
                     std::string& error, relay_link** replaced);

  /// 设备链路断开。返回它属于哪台设备、以及这条链路是否仍是当前隧道
  /// （被顶掉的旧链路断开时 `current` 为假）。
  void detach_device(relay_link* link, std::string& device_id, bool& current);

  /// 打开一条观看流。`websocket` 为真时是 WS 流，否则是 HTTP 流；
  /// `target` 是主机侧请求目标（以 `/` 开头，含查询串）。
  /// 失败原因见 `error`：`tunnel_offline` / `too_many_viewers`。
  ///
  /// 链路的所有权交给 hub：它在观看流结束前一直持有这份 `shared_ptr`，
  /// 这样 HTTP 观看侧不必为了保活再制造一次自引用环。
  bool open_viewer(std::shared_ptr<relay_link> link,
                   const std::string& device_id, const std::string& target,
                   bool websocket, std::string& error);

  /// 观看流结束：通知主机侧关闭对应本地连接。
  void close_viewer(relay_link* link);

  /// 观看侧 → 主机侧。`binary` 只对 WebSocket 流有意义。
  bool forward_to_device(relay_link* viewer, const char* data, std::size_t len,
                         bool binary);

  /// 主机侧 → 观看侧。返回 false 表示帧无法解析或没有对应观看流
  /// （例如流已经关闭），调用方可以忽略。
  bool forward_to_viewer(relay_link* device, const char* data, std::size_t len);

  stats_snapshot stats();

  /// 该链路是否是某台设备的当前隧道（用于入口分发）。
  bool is_device_link(relay_link* link);

  /// 该链路是否是一条观看流（HTTP 或 WebSocket）。
  bool is_viewer_link(relay_link* link);

  /// 这些是帧格式的公开定义，观看侧与主机侧（测试里也有）共用；线上格式
  /// 改动必须两边同时改。
  static constexpr std::size_t kFrameHeaderBytes = 6;
  static constexpr std::uint8_t kFrameTypeOpen = 1;
  static constexpr std::uint8_t kFrameTypeData = 2;
  static constexpr std::uint8_t kFrameTypeClose = 3;
  /// OPEN 帧：bit0=1 表示这是一个 WebSocket 观看流；DATA 帧：bit0=1 表示
  /// 这一条消息应以 WebSocket 二进制帧收发，否则是文本帧。
  static constexpr std::uint8_t kFrameFlagBinary = 1;
  /// DATA 帧：bit0 之外再置这一位表示"同一条 WebSocket 消息还有后续帧"。
  /// 一条消息在隧道上按 [<=kMaxFramePayload] 分片，最后一片不带此位；HTTP
  /// 流从不置位。这样观看侧/主机侧都不需要解析隧道里的协议，只需要按位重组。
  static constexpr std::uint8_t kFrameFlagMore = 2;
  /// 单帧负载上限（64 KiB）。分片粒度只影响内存与延迟，不改变语义。
  static constexpr std::size_t kMaxFramePayload = 64u * 1024u;

 private:
  struct stream {
    std::uint32_t id = 0;
    bool websocket = false;
    std::shared_ptr<relay_link> viewer;
  };
  struct device_entry {
    relay_link* link = nullptr;
    /// 流号 → 观看流。流号在这台设备内单调递增，永不复用。
    std::map<std::uint32_t, stream> streams;
    std::uint32_t next_stream = 1;
  };
  /// 观看链路 → (device_id, 流号) 的反向索引。观看侧每来一块字节都要找
  /// 目标设备，扫一遍 devices_ 是 O(设备数)，这里直接查一次。
  struct viewer_ref {
    std::string device_id;
    std::uint32_t stream = 0;
    std::shared_ptr<relay_link> link;
  };

  static void encode_frame(std::string& out, std::uint8_t type,
                           std::uint32_t stream, std::uint8_t flags,
                           const char* data, std::size_t len);
  /// 解析一帧；失败返回 false。
  static bool decode_frame(const char* data, std::size_t len,
                           std::uint8_t& type, std::uint32_t& stream,
                           std::uint8_t& flags, const char*& payload,
                           std::size_t& payload_len);

  std::mutex mutex_;
  std::map<std::string, device_entry> devices_;
  std::map<relay_link*, viewer_ref> viewers_;
};

}  // namespace molink
