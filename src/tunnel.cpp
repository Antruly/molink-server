#include "tunnel.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "relay.h"

namespace molink {

void tunnel_hub::encode_frame(std::string& out, std::uint8_t type,
                              std::uint32_t stream, std::uint8_t flags,
                              const char* data, std::size_t len) {
  const std::size_t start = out.size();
  out.resize(start + kFrameHeaderBytes + len);
  char* p = &out[start];
  p[0] = static_cast<char>(type);
  p[1] = static_cast<char>((stream >> 24) & 0xff);
  p[2] = static_cast<char>((stream >> 16) & 0xff);
  p[3] = static_cast<char>((stream >> 8) & 0xff);
  p[4] = static_cast<char>(stream & 0xff);
  p[5] = static_cast<char>(flags);
  if (len > 0) std::memcpy(p + kFrameHeaderBytes, data, len);
}

bool tunnel_hub::decode_frame(const char* data, std::size_t len,
                              std::uint8_t& type, std::uint32_t& stream,
                              std::uint8_t& flags, const char*& payload,
                              std::size_t& payload_len) {
  if (data == nullptr || len < kFrameHeaderBytes) return false;
  const auto* p = reinterpret_cast<const unsigned char*>(data);
  type = p[0];
  stream = (static_cast<std::uint32_t>(p[1]) << 24) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 8) |
           static_cast<std::uint32_t>(p[4]);
  flags = p[5];
  payload = data + kFrameHeaderBytes;
  payload_len = len - kFrameHeaderBytes;
  return true;
}

bool tunnel_hub::attach_device(relay_link* link, const std::string& device_id,
                               std::string& error, relay_link** replaced) {
  *replaced = nullptr;
  if (link == nullptr || device_id.empty()) {
    error = "device id is required";
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  device_entry& entry = devices_[device_id];
  if (entry.link != nullptr && entry.link != link) {
    // 新隧道顶掉旧隧道：旧链路上的观看流全部关闭，旧链路由调用方关闭。
    *replaced = entry.link;
    for (auto& item : entry.streams) {
      if (item.second.viewer) {
        viewers_.erase(item.second.viewer.get());
        item.second.viewer->close_link("tunnel replaced");
      }
    }
    entry.streams.clear();
  }
  entry.link = link;
  return true;
}

void tunnel_hub::detach_device(relay_link* link, std::string& device_id,
                               bool& current) {
  device_id.clear();
  current = false;
  if (link == nullptr) return;
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if (it->second.link != link) continue;
    device_id = it->first;
    current = true;
    for (auto& item : it->second.streams) {
      if (item.second.viewer) {
        viewers_.erase(item.second.viewer.get());
        item.second.viewer->close_link("tunnel closed");
      }
    }
    devices_.erase(it);
    return;
  }
}

bool tunnel_hub::open_viewer(std::shared_ptr<relay_link> link,
                             const std::string& device_id,
                             const std::string& target, bool websocket,
                             std::string& error) {
  error.clear();
  if (!link || device_id.empty()) {
    error = "device id is required";
    return false;
  }
  relay_link* device = nullptr;
  std::uint32_t stream_id = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = devices_.find(device_id);
    if (found == devices_.end() || found->second.link == nullptr) {
      error = "tunnel_offline";
      return false;
    }
    device_entry& entry = found->second;
    if (entry.streams.size() >= kMaxViewersPerDevice) {
      error = "too_many_viewers";
      return false;
    }
    // 流号单调递增，跳过 0（0 留给"无流"）以及已经回收的号。
    stream_id = entry.next_stream++;
    while (stream_id == 0 || entry.streams.count(stream_id) != 0) {
      stream_id = entry.next_stream++;
    }
    stream value;
    value.id = stream_id;
    value.websocket = websocket;
    value.viewer = link;
    entry.streams[stream_id] = value;
    viewers_[link.get()] = viewer_ref{device_id, stream_id, link};
    device = entry.link;
  }
  std::string frame;
  encode_frame(frame, kFrameTypeOpen, stream_id,
               websocket ? kFrameFlagBinary : 0, target.data(), target.size());
  device->send_data(frame.data(), frame.size(), false, nullptr);
  return true;
}

void tunnel_hub::close_viewer(relay_link* link) {
  if (link == nullptr) return;
  relay_link* device = nullptr;
  std::uint32_t stream_id = 0;
  std::shared_ptr<relay_link> keep;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto ref = viewers_.find(link);
    if (ref == viewers_.end()) return;
    stream_id = ref->second.stream;
    auto found = devices_.find(ref->second.device_id);
    if (found != devices_.end()) {
      auto s = found->second.streams.find(stream_id);
      if (s != found->second.streams.end()) keep = std::move(s->second.viewer);
      found->second.streams.erase(stream_id);
      device = found->second.link;
    }
    viewers_.erase(ref);
  }
  if (device == nullptr) return;
  std::string frame;
  encode_frame(frame, kFrameTypeClose, stream_id, 0, nullptr, 0);
  device->send_data(frame.data(), frame.size(), false, nullptr);
}

bool tunnel_hub::forward_to_device(relay_link* viewer, const char* data,
                                   std::size_t len, bool binary) {
  if (viewer == nullptr || (data == nullptr && len > 0)) return false;
  relay_link* device = nullptr;
  std::uint32_t stream_id = 0;
  bool websocket = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto ref = viewers_.find(viewer);
    if (ref == viewers_.end()) return false;
    stream_id = ref->second.stream;
    auto found = devices_.find(ref->second.device_id);
    if (found == devices_.end()) return false;
    device = found->second.link;
    auto entry = found->second.streams.find(stream_id);
    if (entry == found->second.streams.end()) return false;
    websocket = entry->second.websocket;
  }
  if (device == nullptr) return false;

  // HTTP 流是字节流，一块一块原样转发；WebSocket 流的一条消息要保住消息
  // 边界，所以同一条消息的各个分片带"还有后续"，最后一片才落边界。
  const std::uint8_t base =
      (websocket && binary) ? kFrameFlagBinary : 0;
  if (len == 0) {
    std::string frame;
    encode_frame(frame, kFrameTypeData, stream_id, base, nullptr, 0);
    device->send_data(frame.data(), frame.size(), false, nullptr);
    return true;
  }
  std::size_t offset = 0;
  while (offset < len) {
    const std::size_t chunk = std::min(kMaxFramePayload, len - offset);
    const bool more = offset + chunk < len;
    const std::uint8_t flags =
        static_cast<std::uint8_t>(base | (more ? kFrameFlagMore : 0));
    std::string frame;
    encode_frame(frame, kFrameTypeData, stream_id, flags, data + offset,
                 chunk);
    device->send_data(frame.data(), frame.size(), false, nullptr);
    offset += chunk;
  }
  return true;
}

bool tunnel_hub::forward_to_viewer(relay_link* device, const char* data,
                                   std::size_t len) {
  std::uint8_t type = 0;
  std::uint32_t stream_id = 0;
  std::uint8_t flags = 0;
  const char* payload = nullptr;
  std::size_t payload_len = 0;
  if (!decode_frame(data, len, type, stream_id, flags, payload, payload_len)) {
    return false;
  }
  if (type != kFrameTypeData && type != kFrameTypeClose) return false;

  std::shared_ptr<relay_link> viewer;
  bool channel_binary = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = devices_.begin(); it != devices_.end(); ++it) {
      if (it->second.link != device) continue;
      auto s = it->second.streams.find(stream_id);
      if (s == it->second.streams.end()) return false;
      viewer = s->second.viewer;
      channel_binary = s->second.websocket;
      if (type == kFrameTypeClose) {
        if (viewer) viewers_.erase(viewer.get());
        it->second.streams.erase(s);
      }
      break;
    }
  }
  if (!viewer) return false;

  if (type == kFrameTypeClose) {
    viewer->close_link("stream closed");
    return true;
  }
  const bool binary = channel_binary && (flags & kFrameFlagBinary) != 0;
  viewer->send_data(payload, payload_len, !binary, nullptr);
  return true;
}

bool tunnel_hub::is_device_link(relay_link* link) {
  if (link == nullptr) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& item : devices_) {
    if (item.second.link == link) return true;
  }
  return false;
}

bool tunnel_hub::is_viewer_link(relay_link* link) {
  if (link == nullptr) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  return viewers_.find(link) != viewers_.end();
}

tunnel_hub::stats_snapshot tunnel_hub::stats() {
  stats_snapshot out;
  std::lock_guard<std::mutex> lock(mutex_);
  out.devices = devices_.size();
  out.viewers = viewers_.size();
  return out;
}

}  // namespace molink
