#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

#include "server.h"
#include "chat_template.h"
#include "tokenizer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rdna4 {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024 * 1024;
constexpr int kMaxChatRounds = 10;
constexpr const char* kCycleNotice = "\n\n[Se interrumpió la generación por repetición.]";
constexpr const char* kToolFormatError = "Error de formato. No se ejecutó la herramienta.";

std::string ascii_lower(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string trim_ows(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r')) ++b;
  size_t e = sv.size();
  while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r')) --e;
  return std::string(sv.substr(b, e - b));
}

int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string format_wsa_error(const char* prefix, int code) {
  char buf[128];
  std::snprintf(buf, sizeof(buf), "%s (WSA error %d)", prefix, code);
  return std::string(buf);
}

const char* http_status_text(int code) {
  switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    default: return "Error";
  }
}

bool send_all(SOCKET sock, const char* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    int chunk = static_cast<int>(std::min<size_t>(len - off, 1024 * 1024));
    int n = ::send(sock, data + off, chunk, 0);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool send_all(SOCKET sock, std::string_view sv) {
  return send_all(sock, sv.data(), sv.size());
}

// A queued streaming request opens its event stream before the engine is free.
// Each connection runs on its own thread, so this state belongs to one request.
thread_local bool g_stream_open = false;
thread_local double g_queue_wait_ms = 0.0;

bool send_json_response(const HttpWrite& write, int code, const json::Value& body_val) {
  std::string body = json::dumps(body_val);
  std::string hdr = "HTTP/1.1 " + std::to_string(code) + " " + http_status_text(code) +
                    "\r\nContent-Type: application/json\r\nContent-Length: " +
                    std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n";
  return write(hdr) && write(body);
}

bool send_error_json(const HttpWrite& write, int code, std::string_view msg, const char* error_code = nullptr) {
  json::Value err = json::Value::object();
  err.set("message", json::Value(msg));
  err.set("type", code < 500 ? "invalid_request_error" : "server_error");
  if (error_code) err.set("code", error_code);
  json::Value root = json::Value::object();
  root.set("error", std::move(err));
  if (g_stream_open) {
    // The HTTP status is already committed, so the error has to travel in-band.
    return write("data: " + json::dumps_compact(root) + "\n\ndata: [DONE]\n\n");
  }
  return send_json_response(write, code, root);
}

MultimodalImageInput decode_image_url(std::string_view url, uint64_t max_bytes) {
  constexpr std::string_view prefix = "data:image/";
  constexpr std::string_view separator = ";base64,";
  const auto end = url.find(';');
  if (!url.starts_with(prefix) || end == url.npos || end <= prefix.size() ||
      !url.substr(end).starts_with(separator)) {
    throw std::invalid_argument("expected a data:image/...;base64,... URL");
  }
  if (!std::isalnum(static_cast<unsigned char>(url[prefix.size()])))
    throw std::invalid_argument("invalid image MIME type");
  for (unsigned char c : url.substr(prefix.size(), end - prefix.size())) {
    if (!std::isalnum(c) && c != '.' && c != '+' && c != '-' && c != '_')
      throw std::invalid_argument("invalid image MIME type");
  }

  auto data = url.substr(end + separator.size());
  if (data.empty() || data.size() % 4) throw std::invalid_argument("invalid base64 image length");
  const size_t padding = data.ends_with("==") ? 2 : data.ends_with('=') ? 1 : 0;
  const size_t size = data.size() / 4 * 3 - padding;
  if (size > max_bytes) throw std::invalid_argument("image exceeds max_image_bytes");
  data.remove_suffix(padding);

  MultimodalImageInput image;
  image.mime = ascii_lower(url.substr(5, end - 5));
  image.bytes.reserve(size);
  uint32_t bits = 0;
  int pending = 0;
  for (unsigned char c : data) {
    unsigned value;
    if (c >= 'A' && c <= 'Z') value = c - 'A';
    else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
    else if (c >= '0' && c <= '9') value = c - '0' + 52;
    else if (c == '+') value = 62;
    else if (c == '/') value = 63;
    else throw std::invalid_argument("invalid base64 image character or padding");
    bits = (bits << 6) | value;
    pending += 6;
    if (pending >= 8) {
      pending -= 8;
      image.bytes.push_back(static_cast<uint8_t>(bits >> pending));
    }
  }
  if (bits & ((1u << pending) - 1)) throw std::invalid_argument("invalid base64 image padding bits");
  // The projector receives only bytes, so catch conflicting MIME declarations
  // here. The actual decoder checks the full header, dimensions and contents.
  const std::string_view raw(reinterpret_cast<const char*>(image.bytes.data()), image.bytes.size());
  if ((raw.starts_with("\x89PNG\r\n\x1a\n") && image.mime != "image/png" && image.mime != "image/x-png") ||
      (raw.starts_with("\xff\xd8\xff") && image.mime != "image/jpeg" && image.mime != "image/jpg" &&
       image.mime != "image/pjpeg") ||
      ((raw.starts_with("GIF87a") || raw.starts_with("GIF89a")) && image.mime != "image/gif") ||
      (raw.starts_with("BM") && image.mime != "image/bmp" && image.mime != "image/x-ms-bmp") ||
      (raw.starts_with("RIFF") && raw.size() >= 12 && raw.substr(8, 4) == "WEBP" && image.mime != "image/webp"))
    throw std::invalid_argument("image MIME type does not match the data");
  return image;
}

std::vector<MultimodalImageInput> extract_images(const json::Value& req, const RegisteredModelInfo& model) {
  if (!model.has_projector) throw std::invalid_argument("selected model has no image projector configured");
  std::vector<MultimodalImageInput> images;
  for (const auto& message : req.get("messages")->as_array()) {
    const auto* content = message.get("content");
    if (!content || !content->is_array()) {
      if (content && content->is_object())
        throw std::invalid_argument("image parts must be inside a message content array");
      continue;
    }
    for (const auto& part : content->as_array()) {
      if (part.is_array()) throw std::invalid_argument("nested message content arrays are invalid");
      const auto type = part.get_str("type");
      if (type != "image_url" && type != "input_image" && type != "image") continue;
      if (images.size() >= model.max_images) throw std::invalid_argument("too many images (max_images)");
      const auto* payload = part.get("image_url");
      auto alternative = [&](const char* key, bool allowed) {
        if (const auto* field = part.get(key)) {
          if (!allowed || payload) throw std::invalid_argument("invalid or ambiguous image fields");
          payload = field;
        }
      };
      alternative("url", type != "image_url");
      alternative("image", type == "image");
      if (payload && payload->is_object()) payload = payload->get("url");
      if (!payload || !payload->is_string()) throw std::invalid_argument("missing or invalid image URL");
      images.push_back(decode_image_url(payload->as_string(), model.max_image_bytes));
    }
  }
  if (images.empty()) throw std::invalid_argument("expected an image part in a message content array");
  return images;
}

// Finish rendering, projection and context checks before sending any SSE bytes.
bool prepare_prompt(const HttpWrite& client, ModelSession& session, const RegisteredModelInfo& model,
                    const json::Value& req, const std::vector<MultimodalImageInput>& images,
                    bool with_tools, EncodedPrompt& out) {
  std::string prompt;
  RenderedPrompt rendered;
  try {
    if (images.empty()) {
      prompt = with_tools ? render_tools(req) : render_plain(req);
    } else {
      const auto marker = session.media_marker();
      rendered = with_tools ? render_tools_multimodal(req, marker) : render_plain_multimodal(req, marker);
    }
  } catch (const std::exception& e) {
    send_error_json(client, 400, e.what());
    return false;
  }
  if (images.empty()) {
    out.ids = session.encode(prompt, true);
  } else {
    std::string error;
    bool client_error = false;
    if (!session.prepare_multimodal(rendered, images, out, error, client_error)) {
      send_error_json(client, client_error ? 400 : 500, error);
      return false;
    }
  }
  if (out.ids.size() >= static_cast<size_t>(model.context_length)) {
    send_error_json(client, 400, "context full");
    return false;
  }
  return true;
}

bool send_sse_headers(const HttpWrite& write) {
  if (g_stream_open) return true;
  static constexpr std::string_view kHdr =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Cache-Control: no-cache\r\n"
      "Connection: close\r\n\r\n";
  if (!write(kHdr)) return false;
  g_stream_open = true;
  return true;
}

bool send_sse_chunk(const HttpWrite& write,
                    const json::Value& base,
                    const json::Value& delta,
                    const char* finish_reason = nullptr,
                    const json::Value* usage = nullptr,
                    const json::Value* prefill_progress = nullptr) {
  json::Value choice = json::Value::object();
  choice.set("index", 0);
  choice.set("delta", delta);
  choice.set("finish_reason", finish_reason ? json::Value(finish_reason) : json::Value(nullptr));

  json::Value choices = json::Value::array();
  choices.push_back(std::move(choice));

  json::Value pkt = base;
  pkt.set("object", json::Value("chat.completion.chunk"));
  pkt.set("choices", std::move(choices));
  if (usage && !usage->is_null()) {
    pkt.set("usage", *usage);
  }
  if (prefill_progress) {
    pkt.set("prefill_progress", *prefill_progress);
  }

  std::string frame = "data: " + json::dumps_compact(pkt) + "\n\n";
  return write(frame);
}

auto make_prefill_reporter(const HttpWrite& client, const json::Value& base, bool inkling, bool& client_broken) {
  return [client, &base, inkling, &client_broken](int loaded, int total, int cached,
                                                 int computed, double elapsed_ms) {
    if (!std::isfinite(elapsed_ms) || elapsed_ms < 0.0) elapsed_ms = 0.0;
    const int remaining = total - loaded;
    const double tok_s = computed > 0 && elapsed_ms >= 50.0 ? computed * 1000.0 / elapsed_ms : 0.0;
    const double eta_s = tok_s > 0.0 ? remaining / tok_s : 0.0;
    json::Value progress = json::Value::object();
    progress.set("loaded", loaded);
    progress.set("total", total);
    progress.set("cached", cached);
    progress.set("computed", computed);
    progress.set("remaining", remaining);
    progress.set("elapsed_ms", elapsed_ms);
    progress.set("tok_s", tok_s);
    progress.set("eta_s", std::isfinite(eta_s) ? eta_s : 0.0);

    if (inkling) {
      char comment[96];
      std::snprintf(comment, sizeof(comment), ": inkling-prefill %d %d %d %.0f\n\n",
                    loaded, total, computed, std::min(elapsed_ms, static_cast<double>(UINT32_MAX)));
      if (!client(comment)) {
        client_broken = true;
        return false;
      }
    }
    client_broken = !send_sse_chunk(client, base, json::Value::object(), nullptr, nullptr, &progress);
    return !client_broken;
  };
}

bool send_sse_done(const HttpWrite& write) {
  static constexpr std::string_view kDone = "data: [DONE]\n\n";
  return write(kDone);
}

bool send_chat_completion_response(const HttpWrite& write,
                                   const json::Value& base,
                                   json::Value message,
                                   const char* finish_reason,
                                   const json::Value& usage) {
  json::Value choice = json::Value::object();
  choice.set("index", 0);
  choice.set("message", std::move(message));
  choice.set("finish_reason", json::Value(finish_reason));

  json::Value choices = json::Value::array();
  choices.push_back(std::move(choice));

  json::Value resp = base;
  resp.set("object", json::Value("chat.completion"));
  if (!usage.is_null() && !usage.empty()) {
    resp.set("usage", usage);
  }
  resp.set("choices", std::move(choices));
  return send_json_response(write, 200, resp);
}

struct HttpRequest {
  std::string method;
  std::string path;
  std::unordered_map<std::string, std::string> headers;
  std::string body;
};

/// Buffered socket reader preserving pre-read bytes across header/body boundaries.
class SocketReader {
public:
  explicit SocketReader(SOCKET sock) : sock_(sock) {}

  void seed(std::string initial) {
    buf_ = std::move(initial);
    pos_ = 0;
  }

  bool read_line(std::string& out, size_t max_len) {
    out.clear();
    while (true) {
      for (size_t i = pos_; i < buf_.size(); ++i) {
        if (buf_[i] == '\n') {
          size_t end = i;
          if (end > pos_ && buf_[end - 1] == '\r') --end;
          if (out.size() + (end - pos_) > max_len) return false;
          out.append(buf_, pos_, end - pos_);
          pos_ = i + 1;
          compact_if_empty();
          return true;
        }
      }
      size_t avail = buf_.size() - pos_;
      if (out.size() + avail > max_len) return false;
      out.append(buf_, pos_, avail);
      buf_.clear();
      pos_ = 0;
      if (!fill()) return false;
    }
  }

  bool read_exact(size_t n, std::string& out) {
    size_t start_size = out.size();
    out.reserve(start_size + n);
    while (n > 0) {
      if (pos_ < buf_.size()) {
        size_t take = std::min(n, buf_.size() - pos_);
        out.append(buf_, pos_, take);
        pos_ += take;
        n -= take;
        compact_if_empty();
        continue;
      }
      if (!fill()) return false;
    }
    return true;
  }

private:
  bool fill() {
    char tmp[16384];
    int r = ::recv(sock_, tmp, sizeof(tmp), 0);
    if (r <= 0) return false;
    buf_.assign(tmp, static_cast<size_t>(r));
    pos_ = 0;
    return true;
  }

  void compact_if_empty() {
    if (pos_ >= buf_.size()) {
      buf_.clear();
      pos_ = 0;
    }
  }

  SOCKET sock_;
  std::string buf_;
  size_t pos_ = 0;
};

bool parse_hex_size(std::string_view sv, size_t& out) {
  auto semi = sv.find(';');
  if (semi != std::string_view::npos) sv = sv.substr(0, semi);
  std::string trimmed = trim_ows(sv);
  if (trimmed.empty()) return false;
  uint64_t val = 0;
  auto res = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val, 16);
  if (res.ec != std::errc{} || res.ptr != trimmed.data() + trimmed.size()) {
    return false;
  }
  out = static_cast<size_t>(val);
  return static_cast<uint64_t>(out) == val;
}

bool parse_dec_size(std::string_view sv, size_t& out) {
  std::string trimmed = trim_ows(sv);
  if (trimmed.empty()) return false;
  for (char c : trimmed) {
    if (c < '0' || c > '9') return false;
  }
  uint64_t val = 0;
  auto res = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val, 10);
  if (res.ec != std::errc{} || res.ptr != trimmed.data() + trimmed.size()) {
    return false;
  }
  out = static_cast<size_t>(val);
  return static_cast<uint64_t>(out) == val;
}

/// Reads HTTP/1.1 request line, headers, and Content-Length or chunked body.
/// Returns 0 on success, or an HTTP error status code (400/413/431) or -1 on EOF/socket error.
int read_http_request(SOCKET sock, HttpRequest& req, std::string& err_msg) {
  std::string raw;
  size_t hdr_end = std::string::npos;
  size_t sep_len = 4;

  while (true) {
    char tmp[8192];
    int n = ::recv(sock, tmp, sizeof(tmp), 0);
    if (n <= 0) return -1;
    raw.append(tmp, static_cast<size_t>(n));
    hdr_end = raw.find("\r\n\r\n");
    if (hdr_end != std::string::npos) {
      sep_len = 4;
      break;
    }
    size_t lf_end = raw.find("\n\n");
    if (lf_end != std::string::npos) {
      hdr_end = lf_end;
      sep_len = 2;
      break;
    }
    if (raw.size() > kMaxHeaderBytes) {
      err_msg = "Request headers too large";
      return 431;
    }
  }

  std::string_view hdr_block(raw.data(), hdr_end);
  std::string leftover = raw.substr(hdr_end + sep_len);

  size_t line_end = hdr_block.find('\n');
  std::string_view req_line = (line_end == std::string_view::npos) ? hdr_block : hdr_block.substr(0, line_end);
  if (!req_line.empty() && req_line.back() == '\r') req_line.remove_suffix(1);

  size_t sp1 = req_line.find(' ');
  if (sp1 == std::string_view::npos) {
    err_msg = "Malformed request line";
    return 400;
  }
  size_t sp2 = req_line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) {
    err_msg = "Malformed request line";
    return 400;
  }
  req.method = std::string(req_line.substr(0, sp1));
  std::string_view target = req_line.substr(sp1 + 1, sp2 - (sp1 + 1));
  size_t qpos = target.find('?');
  req.path = std::string(qpos == std::string_view::npos ? target : target.substr(0, qpos));

  size_t cur = (line_end == std::string_view::npos) ? hdr_block.size() : line_end + 1;
  while (cur < hdr_block.size()) {
    size_t nl = hdr_block.find('\n', cur);
    std::string_view line = (nl == std::string_view::npos) ? hdr_block.substr(cur) : hdr_block.substr(cur, nl - cur);
    cur = (nl == std::string_view::npos) ? hdr_block.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    std::string key = ascii_lower(trim_ows(line.substr(0, colon)));
    std::string val = trim_ows(line.substr(colon + 1));
    req.headers[std::move(key)] = std::move(val);
  }

  if (auto it = req.headers.find("expect"); it != req.headers.end()) {
    if (ascii_lower(it->second) == "100-continue") {
      if (!send_all(sock, "HTTP/1.1 100 Continue\r\n\r\n")) return -1;
    }
  }

  SocketReader reader(sock);
  reader.seed(std::move(leftover));

  auto te_it = req.headers.find("transfer-encoding");
  bool is_chunked = (te_it != req.headers.end() && ascii_lower(te_it->second).find("chunked") != std::string::npos);

  if (is_chunked) {
    std::string line;
    while (true) {
      if (!reader.read_line(line, 4096)) {
        err_msg = "Incomplete chunked body";
        return 400;
      }
      size_t chunk_sz = 0;
      if (!parse_hex_size(line, chunk_sz)) {
        err_msg = "Invalid chunk size";
        return 400;
      }
      if (chunk_sz == 0) {
        // Consume optional trailers until blank line.
        while (reader.read_line(line, 4096)) {
          if (line.empty()) break;
        }
        break;
      }
      if (chunk_sz > kMaxBodyBytes || req.body.size() + chunk_sz > kMaxBodyBytes) {
        err_msg = "Request body exceeds 16 MiB limit";
        return 413;
      }
      if (!reader.read_exact(chunk_sz, req.body)) {
        err_msg = "Truncated chunk data";
        return 400;
      }
      // Consume trailing CRLF after chunk payload.
      if (!reader.read_line(line, 16) || !line.empty()) {
        err_msg = "Malformed chunk terminator";
        return 400;
      }
    }
    return 0;
  }

  if (auto cl_it = req.headers.find("content-length"); cl_it != req.headers.end()) {
    size_t cl = 0;
    if (!parse_dec_size(cl_it->second, cl)) {
      err_msg = "Invalid Content-Length";
      return 400;
    }
    if (cl > kMaxBodyBytes) {
      err_msg = "Request body exceeds 16 MiB limit";
      return 413;
    }
    if (cl > 0 && !reader.read_exact(cl, req.body)) {
      err_msg = "Truncated request body";
      return 400;
    }
  }
  return 0;
}

json::Value build_usage(int prompt_tokens,
                        int completion_tokens,
                        double first_prefill_ms,
                        double total_decode_ms,
                        int cached_tokens,
                        int retries,
                        int spec_accepted,
                        bool sampled) {
  int uncached = std::max(0, prompt_tokens - cached_tokens);
  double prefill_tps = (uncached > 0 && first_prefill_ms > 0.0)
      ? (static_cast<double>(uncached) * 1000.0 / first_prefill_ms)
      : 0.0;
  double decode_tps = (completion_tokens > 0 && total_decode_ms > 0.0)
      ? (static_cast<double>(completion_tokens) * 1000.0 / total_decode_ms)
      : 0.0;

  json::Value u = json::Value::object();
  u.set("prompt_tokens", prompt_tokens);
  u.set("completion_tokens", completion_tokens);
  u.set("total_tokens", prompt_tokens + completion_tokens);
  u.set("prompt_token/s", prefill_tps);
  u.set("response_token/s", decode_tps);
  json::Value details = json::Value::object();
  details.set("cached_tokens", cached_tokens);
  u.set("prompt_tokens_details", std::move(details));
  u.set("muse_cached", cached_tokens);
  u.set("muse_uncached", uncached);
  u.set("muse_prefill_ms", first_prefill_ms);
  u.set("muse_decode_ms", total_decode_ms);
  u.set("muse_retries", retries);
  u.set("muse_speculative", spec_accepted);
  u.set("muse_sampled", sampled ? 1 : 0);
  u.set("muse_compact", 0);
  return u;
}

int resolve_max_tokens(const json::Value& req, int default_max) {
  int64_t val = 0;
  if (const json::Value* v = req.get("max_tokens"); v && v->is_number()) {
    val = v->as_int();
  }
  if (val <= 0) {
    if (const json::Value* v = req.get("max_completion_tokens"); v && v->is_number()) {
      val = v->as_int();
    }
  }
  if (val <= 0) return default_max;
  return static_cast<int>(std::min<int64_t>(val, default_max));
}

const json::Value* request_tools(const json::Value& req) {
  const auto* tools = req.get("tools");
  return tools && tools->is_array() && !tools->empty() ? tools : nullptr;
}

struct RouteEntry {
  std::string name;
  std::vector<int> ids;
  bool is_planning = false;
};

constexpr int kFinalReserve = 512;

int self_token_budget(std::string_view level, int remaining) {
  if (level == "off") return 0;
  int ceiling = 8192;
  if (level == "low") ceiling = 1024;
  else if (level == "medium") ceiling = 2048;
  else if (level == "xhigh") ceiling = 12288;
  return std::min(ceiling, std::max(kFinalReserve, remaining - kFinalReserve));
}

std::string canonical_tool_sig(const std::string& name, const json::Value* args_v) {
  std::string canon;
  if (args_v) {
    if (args_v->is_string()) {
      json::Value parsed;
      if (json::try_parse(args_v->as_string(), parsed)) {
        canon = json::dumps_compact(parsed);
      } else {
        canon = trim_ows(args_v->as_string());
      }
    } else {
      canon = json::dumps_compact(*args_v);
    }
  }
  return name + "\n" + canon;
}

std::string last_consecutive_tool_sig(const json::Value& req) {
  const json::Value* msgs_v = req.get("messages");
  if (!msgs_v || !msgs_v->is_array()) return "";
  const auto& msgs = msgs_v->as_array();
  for (size_t i = msgs.size(); i > 0; --i) {
    const auto& m = msgs[i - 1];
    std::string role = m.get_str("role", "");
    if (role == "user" || role == "system" || role == "developer") {
      return "";
    }
    if (role == "tool") {
      continue;
    }
    if (role == "assistant") {
      const json::Value* tcs = m.get("tool_calls");
      if (!tcs || !tcs->is_array() || tcs->empty()) return "";
      const auto& last_tc = tcs->as_array().back();
      const json::Value* fn = last_tc.get("function");
      if (!fn || !fn->is_object()) return "";
      std::string fname = fn->get_str("name", "");
      if (fname.empty()) return "";
      return canonical_tool_sig(fname, fn->get("arguments"));
    }
    return "";
  }
  return "";
}

} // namespace

struct HttpServer::Impl {
  explicit Impl(ServerCallbacks callbacks) : cb(std::move(callbacks)) {
    WSADATA wsa{};
    wsa_ok = (::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    last_usage = json::Value::object();
  }

  ~Impl() {
    stop();
    wait_for_workers();
    if (wsa_ok) {
      ::WSACleanup();
    }
  }

  void stop() {
    running.store(false);
    std::lock_guard<std::mutex> lk(sock_mu);
    if (listen_sock != INVALID_SOCKET) {
      ::closesocket(listen_sock);
      listen_sock = INVALID_SOCKET;
    }
    for (SOCKET cs : client_socks) {
      ::shutdown(cs, SD_BOTH);
    }
  }

  void wait_for_workers() {
    std::unique_lock<std::mutex> lk(worker_mu);
    worker_cv.wait(lk, [&]() { return active_workers == 0; });
  }

  void handle_connection(SOCKET client);
  void handle_chat_completions(std::string_view body, const HttpWrite& client, bool inkling_prefill);
  void record_usage(std::string model, json::Value usage) {
    std::lock_guard lock(status_mu);
    last_model = std::move(model);
    last_usage = std::move(usage);
  }
  ServerCallbacks cb;
  bool wsa_ok = false;

  // One request runs on the GPU at a time. The rest wait here, where a
  // streaming client can be kept alive, instead of inside the model lock.
  std::mutex gate_mu;
  std::condition_variable gate_cv;
  bool gate_busy = false;

  std::atomic<bool> running{false};
  std::mutex sock_mu;
  SOCKET listen_sock = INVALID_SOCKET;
  std::unordered_set<SOCKET> client_socks;

  std::mutex worker_mu;
  std::condition_variable worker_cv;
  size_t active_workers = 0;

  std::mutex status_mu;
  std::string last_model;
  json::Value last_usage;
};

HttpServer::HttpServer(ServerCallbacks cb) : impl_(std::make_unique<Impl>(std::move(cb))) {}

HttpServer::~HttpServer() = default;

void HttpServer::stop() {
  impl_->stop();
}

bool HttpServer::serve(const std::string& host, int port, std::string* err) {
  if (!impl_->wsa_ok) {
    if (err) *err = "WSAStartup failed";
    return false;
  }
  if (impl_->cb.models.empty() || !impl_->cb.with_model || !impl_->cb.active_model) {
    if (err) *err = "ServerCallbacks requires registered models and model access callbacks";
    return false;
  }
  if (port <= 0 || port > 65535) {
    if (err) *err = "Invalid port";
    return false;
  }

  struct addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  std::string host_str = host.empty() ? "127.0.0.1" : host;
  std::string port_str = std::to_string(port);
  struct addrinfo* res = nullptr;
  int gai = ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    hints.ai_family = AF_UNSPEC;
    gai = ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &res);
  }
  if (gai != 0 || !res) {
    if (err) *err = format_wsa_error("getaddrinfo failed", gai);
    return false;
  }

  SOCKET ls = INVALID_SOCKET;
  int last_err = 0;
  for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
    SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (s == INVALID_SOCKET) {
      last_err = ::WSAGetLastError();
      continue;
    }
    int yes = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    if (::bind(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == SOCKET_ERROR) {
      last_err = ::WSAGetLastError();
      ::closesocket(s);
      continue;
    }
    if (::listen(s, SOMAXCONN) == SOCKET_ERROR) {
      last_err = ::WSAGetLastError();
      ::closesocket(s);
      continue;
    }
    ls = s;
    break;
  }
  ::freeaddrinfo(res);

  if (ls == INVALID_SOCKET) {
    if (err) *err = format_wsa_error("Failed to bind/listen", last_err);
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(impl_->sock_mu);
    impl_->listen_sock = ls;
    impl_->running.store(true);
  }

  while (impl_->running.load()) {
    SOCKET client = ::accept(ls, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      if (!impl_->running.load()) break;
      int werr = ::WSAGetLastError();
      if (werr == WSAEINTR || werr == WSAECONNRESET) continue;
      if (err) *err = format_wsa_error("accept failed", werr);
      break;
    }

    {
      std::lock_guard<std::mutex> lk(impl_->sock_mu);
      if (!impl_->running.load()) {
        ::closesocket(client);
        break;
      }
      impl_->client_socks.insert(client);
    }
    {
      std::lock_guard<std::mutex> wlk(impl_->worker_mu);
      ++impl_->active_workers;
    }

    std::thread([this, client]() {
      impl_->handle_connection(client);
    }).detach();
  }

  impl_->stop();
  impl_->wait_for_workers();
  return true;
}

void HttpServer::Impl::handle_connection(SOCKET client) {
  struct Guard {
    Impl* self;
    SOCKET s;
    ~Guard() {
      {
        std::lock_guard<std::mutex> lk(self->sock_mu);
        self->client_socks.erase(s);
      }
      ::shutdown(s, SD_SEND);
      ::closesocket(s);
      {
        std::lock_guard<std::mutex> lk(self->worker_mu);
        --self->active_workers;
        self->worker_cv.notify_all();
      }
    }
  } guard{this, client};

  int nodelay = 1;
  ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  DWORD rcv_timeout_ms = 30000;
  ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_timeout_ms), sizeof(rcv_timeout_ms));

  HttpRequest req;
  std::string err_msg;
  int rc = read_http_request(client, req, err_msg);
  if (rc < 0) return;
  const HttpWrite write = [client](std::string_view data) { return send_all(client, data); };
  if (rc > 0) {
    send_error_json(write, rc, err_msg);
    return;
  }

  if (req.method == "GET") {
    if (req.path == "/health") {
      auto active = cb.active_model();
      json::Value models = json::Value::array();
      for (const auto& model : cb.models) models.push_back(model.id);
      json::Value body = json::Value::object();
      body.set("status", "ok");
      body.set("active_model", active.empty() ? json::Value() : json::Value(std::move(active)));
      body.set("models", std::move(models));
      send_json_response(write, 200, body);
      return;
    }
    if (req.path == "/v1/models") {
      json::Value data = json::Value::array();
      for (const auto& entry : cb.models) {
        json::Value model = json::Value::object();
        model.set("id", entry.id);
        model.set("object", "model");
        model.set("owned_by", "local");
        model.set("context_length", entry.context_length);
        model.set("max_output_tokens", entry.max_output_tokens);
        data.push_back(std::move(model));
      }

      json::Value root = json::Value::object();
      root.set("object", json::Value("list"));
      root.set("data", std::move(data));
      send_json_response(write, 200, root);
      return;
    }
    if (req.path == "/status" || req.path == "/muse/status") {
      json::Value root = json::Value::object();
      root.set("status", "ok");
      {
        std::lock_guard<std::mutex> lk(status_mu);
        root.set("model", last_model.empty() ? json::Value() : json::Value(last_model));
        root.set("last", last_usage);
      }
      send_json_response(write, 200, root);
      return;
    }
    send_error_json(write, 404, "Not found");
    return;
  }

  if (req.method == "POST" && req.path == "/v1/chat/completions") {
    const auto header = req.headers.find("x-inkling-prefill");
    handle_chat_completions(req.body, write, header != req.headers.end() && header->second == "1");
    return;
  }

  send_error_json(write, 404, "Not found");
}

void HttpServer::chat_completions(std::string_view body, const HttpWrite& write, bool inkling_prefill) {
  impl_->handle_chat_completions(body, write, inkling_prefill);
}

void HttpServer::Impl::handle_chat_completions(std::string_view body, const HttpWrite& client, bool inkling_prefill) {
  g_stream_open = false;
  g_queue_wait_ms = 0.0;
  if (body.empty()) {
    send_error_json(client, 400, "Empty request body");
    return;
  }

  json::Value req;
  std::string parse_err;
  if (!json::try_parse(body, req, &parse_err) || !req.is_object()) {
    send_error_json(client, 400, parse_err.empty() ? "Invalid JSON body" : parse_err);
    return;
  }

  auto model = cb.models.begin();
  if (const auto* requested = req.get("model")) {
    const auto end = cb.models.end();
    model = requested->is_string()
        ? std::find_if(model, end, [&](const RegisteredModelInfo& entry) {
            return entry.id == requested->as_string();
          })
        : end;
    if (model == end) {
      auto id = requested->is_string() ? requested->as_string() : json::dumps_compact(*requested);
      send_error_json(client, 404, "Model '" + id + "' not found", "model_not_found");
      return;
    }
  } else if (cb.models.size() != 1) {
    send_error_json(client, 400, "Missing required field 'model'");
    return;
  }

  SamplerParams sampler;
  try {
    sampler = SamplerParams::from_json(req, model->sampling_defaults);
  } catch (const std::exception& e) {
    send_error_json(client, 400, e.what());
    return;
  }

  json::Value base = json::Value::object();
  base.set("id", json::Value("chatcmpl-" + std::to_string(now_ns())));
  base.set("model", model->id);
  base.set("created", static_cast<int64_t>(std::time(nullptr)));

  bool stream = req.get_bool("stream", false);
  const int limit = resolve_max_tokens(req, model->max_output_tokens);
  req.set("reasoning_effort", effort(req, cb.default_reasoning_effort));

  bool headers_sent = false;
  auto fail = [&](int code, const char* message) {
    if (!headers_sent) {
      send_error_json(client, code, message);
      return;
    }
    // HTTP status is committed. Report an interrupted stream as an error
    // instead of a successful but empty final answer.
    const auto error = json::Value::object({{"error", json::Value::object({
        {"type", "server_error"}, {"message", message}})}});
    client("data: " + json::dumps_compact(error) + "\n\n");
    send_sse_done(client);
  };
  try {
    std::vector<MultimodalImageInput> images;
    if (request_has_images(req)) {
      try {
        images = extract_images(req, *model);
      } catch (const std::invalid_argument& e) {
        send_error_json(client, 400, e.what());
        return;
      }
    }
    bool broken = false;
    ChatStream events;
    if (stream) {
      events.on_delta = [&](const json::Value& delta) {
        if (!headers_sent) {
          if (!send_sse_headers(client)) {
            broken = true;
            return false;
          }
          headers_sent = true;
        }
        broken = !send_sse_chunk(client, base, delta);
        return !broken;
      };
      events.on_prefill = make_prefill_reporter(client, base, inkling_prefill, broken);
    }

    // Wait for the engine here. A queued streaming client gets its headers and
    // a comment line every 5 s. A silent wait makes clients and proxies give up
    // and report a gateway error.
    {
      std::unique_lock<std::mutex> lk(gate_mu);
      if (gate_busy) {
        const auto waited_from = std::chrono::steady_clock::now();
        while (gate_busy) {
          if (gate_cv.wait_for(lk, std::chrono::seconds(5)) == std::cv_status::timeout && stream) {
            lk.unlock();
            bool alive = send_sse_headers(client);
            if (alive) {
              headers_sent = true;
              alive = client(": queued\n\n");
            }
            lk.lock();
            if (!alive) return;
          }
        }
        g_queue_wait_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - waited_from).count();
      }
      gate_busy = true;
    }
    struct GateGuard {
      Impl* self;
      ~GateGuard() {
        {
          std::lock_guard<std::mutex> lk(self->gate_mu);
          self->gate_busy = false;
        }
        self->gate_cv.notify_one();
      }
    } gate_guard{this};
    if (g_queue_wait_ms > 1000.0) {
      std::printf("[QUEUE] waited %.0f ms for the engine\n", g_queue_wait_ms);
      std::fflush(stdout);
    }

    std::string error;
    ChatResult result;
    if (!cb.with_model(model->id, [&](ModelSession& session) {
          EncodedPrompt prompt;
          if (!prepare_prompt(client, session, *model, req, images, request_tools(req) != nullptr, prompt)) return;
          result = generate_chat(session, std::move(prompt), req, model->context_length, limit, sampler, events);
        }, error)) {
      fail(500, error.c_str());
      return;
    }
    if (broken || result.usage.is_null()) return;
    record_usage(model->id, result.usage);

    const bool has_call = !result.tool_call.is_null();
    json::Value message = json::Value::object();
    if (has_call) {
      if (stream) result.tool_call.set("index", 0);
      json::Value calls = json::Value::array();
      calls.push_back(std::move(result.tool_call));
      message.set("tool_calls", std::move(calls));
    }
    if (stream) {
      if (has_call && !events.on_delta(message)) return;
      if (!send_sse_chunk(client, base, json::Value::object(), result.finish_reason, &result.usage)) return;
      send_sse_done(client);
    } else {
      message.set("role", "assistant");
      message.set("content", has_call && result.content.empty() ? json::Value(nullptr)
                                                               : json::Value(std::move(result.content)));
      if (!result.reasoning.empty()) message.set("reasoning_content", std::move(result.reasoning));
      send_chat_completion_response(client, base, std::move(message), result.finish_reason, result.usage);
    }
  } catch (const std::invalid_argument& e) {
    fail(400, e.what());
  } catch (const std::exception& e) {
    fail(500, e.what());
  }
}

namespace {

std::vector<RouteEntry> make_routes(const ModelSession& session, const json::Value& req,
                                    const json::Value* tools, std::string_view level) {
  if (!tools && level == "off") return {{"user", {}}};

  std::vector<std::string> outputs;
  if (!tools) {
    outputs.push_back("user");
  } else {
    auto names = tool_names(*tools);
    if (names.empty()) throw std::invalid_argument("No valid tool definitions");
    const auto* choice = req.get("tool_choice");
    bool allow_commentary = true;
    if (choice && choice->is_object()) {
      const auto* fn = choice->get("function");
      auto forced = (fn && fn->is_object() ? fn : choice)->get_str("name");
      if (std::find(names.begin(), names.end(), forced) == names.end())
        throw std::invalid_argument("Unknown tool");
      outputs.push_back(std::move(forced));
    } else {
      if (choice && !choice->is_null() && !choice->is_string())
        throw std::invalid_argument("Invalid tool_choice");
      const auto mode = choice && choice->is_string() ? choice->as_string() : "auto";
      if (mode != "auto" && mode != "none" && mode != "required")
        throw std::invalid_argument("Invalid tool_choice");
      if (mode != "required") outputs.push_back("user");
      allow_commentary = mode != "none";
      if (allow_commentary) outputs.insert(outputs.end(), names.begin(), names.end());
    }
    if (allow_commentary) outputs.push_back("commentary");
  }
  if (level != "off") outputs.push_back("self");

  std::vector<RouteEntry> routes;
  std::unordered_set<std::string> seen;
  for (const auto& name : outputs) {
    if (!seen.insert(name).second) continue;
    // Tool prompts already contain " to". Plain prompts end at "assistant".
    auto header = session.encode((tools ? "=" : " to=") + esc_header(name) + "<|message|>", false);
    if (header.empty()) throw std::invalid_argument("Empty recipient encoding");
    routes.push_back({name, std::move(header), name == "self" || name == "commentary"});
  }
  return routes;
}

void drop_planning_routes(std::vector<RouteEntry>& routes) {
  std::erase_if(routes, [](const auto& r) { return r.is_planning; });
}

// Use the same separators in incremental deltas and the completed message.
std::string_view separator(const ChatResult& prior, bool reasoning) {
  if (reasoning) return prior.reasoning.empty() ? "" : "\n";
  return prior.content.empty() ? "" : "\n\n";
}

bool emit_text(const ChatStream& stream, const ChatResult& prior, bool reasoning,
               bool first, std::string text) {
  if (!stream.on_delta || text.empty()) return true;
  if (first) text.insert(0, separator(prior, reasoning));
  auto delta = json::Value::object();
  delta.set(reasoning ? "reasoning_content" : "content", std::move(text));
  return stream.on_delta(delta);
}

void append_text(ChatResult& result, bool reasoning, std::string_view text) {
  if (text.empty()) return;
  auto& dst = reasoning ? result.reasoning : result.content;
  dst.append(separator(result, reasoning)).append(text);
}

struct RoundResult {
  GenResult gen;
  std::string recipient;
  std::string body;
  bool hit_budget = false;
  bool disconnected = false;
};

// Match the constrained header by ID. Only decode body bytes, once per new
// streaming token, even for long reasoning rounds. The token vector is also
// the source of truth after a speculative rewind.
RoundResult generate_round(ModelSession& session, GenRequest request, const std::vector<RouteEntry>& routes,
                           int self_limit, int planning_limit, const ChatStream& stream,
                           const ChatResult& prior) {
  RoundResult result;
  std::vector<int> observed, allowed;
  const auto* direct = routes.front().ids.empty() ? &routes.front() : nullptr;
  const RouteEntry* selected = direct;
  auto match = [&](const std::vector<int>& ids) -> const RouteEntry* {
    for (const auto& route : routes) {
      if (ids.size() >= route.ids.size() && std::equal(route.ids.begin(), route.ids.end(), ids.begin()))
        return &route;
    }
    return nullptr;
  };
  if (!direct) {
    request.allowed_fn = [&](const std::vector<int>& prefix) -> const std::vector<int>* {
      if (selected) return nullptr;
      allowed.clear();
      for (const auto& route : routes) {
        if (prefix.size() < route.ids.size() && std::equal(prefix.begin(), prefix.end(), route.ids.begin())) {
          const int next = route.ids[prefix.size()];
          if (std::find(allowed.begin(), allowed.end(), next) == allowed.end()) allowed.push_back(next);
        }
      }
      return allowed.empty() ? nullptr : &allowed;
    };
  }

  std::string pending;
  bool sent = false;
  auto decode_body = [&](const std::vector<int>& ids) {
    const auto begin = ids.begin() + selected->ids.size();
    const auto end = ids.end() - (begin != ids.end() && is_stop_token(ids.back()));
    pending = session.decode(std::vector<int>(begin, end), true);
    return take_complete_utf8(pending);
  };
  request.on_rewind = [&](size_t keep) {
    observed.resize(keep);
    pending.clear();
    selected = match(observed);
    if (stream.on_delta && selected) {
      // Reconstruct any partial code point at the retained boundary. Already
      // sent SSE bytes cannot be recalled, but must never be replayed.
      sent = !decode_body(observed).empty();
    }
  };
  request.on_token = [&](int token) {
    observed.push_back(token);
    if (!selected) {
      selected = match(observed);
      return true;
    }
    if (is_stop_token(token)) return true;
    const bool self = selected->name == "self";
    if (stream.on_delta && (selected->is_planning || selected->name == "user")) {
      pending.append(session.decode({token}, true));
      auto piece = take_complete_utf8(pending);
      if (!piece.empty()) {
        if (!emit_text(stream, prior, self, !sent, std::move(piece))) {
          result.disconnected = true;
          return false;
        }
        sent = true;
      }
    } else if (stream.on_delta && !stream.on_delta(json::Value::object())) {
      // Preserve tool-generation heartbeats and disconnect cancellation.
      result.disconnected = true;
      return false;
    }
    if (selected->is_planning && static_cast<int>(observed.size()) >= (self ? self_limit : planning_limit)) {
      result.hit_budget = true;
      return false;
    }
    return true;
  };
  result.gen = session.generate(std::move(request));
  if (result.disconnected) return result;
  selected = match(result.gen.out_ids);
  if (selected) {
    result.recipient = selected->name;
    result.body = decode_body(result.gen.out_ids);
  }
  // An incomplete terminal code point is discarded here, never joined to the next recipient.
  return result;
}

} // namespace

ChatResult generate_chat(ModelSession& session, EncodedPrompt prompt, const json::Value& req,
                         int context_length, int limit, const SamplerParams& sampler,
                         const ChatStream& stream) {
  const auto* tools = request_tools(req);
  const auto level = effort(req);
  auto routes = make_routes(session, req, tools, level);
  auto& ids = prompt.ids;
  const auto continuation = session.encode(tools ? "<|start|>assistant to" : "<|start|>assistant", false);
  auto free_context = [&] { return context_length - static_cast<int>(ids.size()); };

  // A tiny max_tokens can be smaller than the user header itself. Put that
  // deterministic header in the prompt so even max_tokens=1 can return text.
  if (!tools && limit <= static_cast<int>(routes.front().ids.size())) {
    const auto& header = routes.front().ids;
    ids.insert(ids.end(), header.begin(), header.end());
    routes = {{"user", {}}};
  }
  int min_final = 0;
  for (const auto& route : routes) {
    if (route.is_planning) continue;
    const int needed = static_cast<int>(route.ids.size()) + 1;
    if (!min_final || needed < min_final) min_final = needed;
  }
  if (!min_final) throw std::invalid_argument("Missing final recipient");
  const int initial = std::min(limit, free_context());
  if (initial < min_final) throw std::invalid_argument("Insufficient space for a recipient and answer");
  const int prompt_tokens = static_cast<int>(ids.size());
  int self_budget = self_token_budget(level, initial);
  // The requested 512-token budget floor can exceed a small request. Even
  // then leave a header plus up to four byte tokens for one UTF-8 character.
  const int reserve = std::max(min_final + 3, std::min(kFinalReserve, initial - self_budget));
  const auto prev_tool_sig = tools ? last_consecutive_tool_sig(req) : std::string{};
  std::unordered_set<std::string> recent_bodies;
  SamplerParams round_sampler = sampler;
  ChatResult result;
  int total_out = 0, cached = 0, retries = 0, accepted = 0;
  int dup_retries = 0, tool_cyc_retries = 0, format_retries = 0;
  bool retried_empty = false;
  double prefill_ms = 0, decode_ms = 0;
  if (stream.on_delta && !stream.on_delta(json::Value::object({{"role", "assistant"}}))) return {};

  for (int round = 0; round < kMaxChatRounds; ++round) {
    // Only model-generated IDs count against max_tokens. Inserted EOM,
    // continuation headers and retry feedback also use physical KV slots.
    const int remaining = std::min(limit - total_out, free_context());
    const int plan_limit = std::min(remaining, free_context() - 1 - static_cast<int>(continuation.size())) - reserve;
    const int self_limit = std::min(self_budget, plan_limit);
    std::erase_if(routes, [&](const RouteEntry& route) {
      const int cap = !route.is_planning ? remaining : route.name == "self" ? self_limit : plan_limit;
      return (route.is_planning && round + 1 == kMaxChatRounds) ||
             cap <= static_cast<int>(route.ids.size());
    });
    if (routes.empty()) break;

    GenRequest request;
    if (routes.front().ids.empty()) {
      // The direct path cannot continue with another recipient.
      request.prompt_ids = std::move(ids);
      request.image_spans = std::move(prompt.image_spans);
    } else {
      request.prompt_ids = ids;
      request.image_spans = prompt.image_spans;
    }
    request.max_new = remaining;
    request.sampler = round_sampler;
    request.external = round == 0;
    if (round == 0) request.on_prefill = stream.on_prefill;
    auto message = generate_round(session, std::move(request), routes, self_limit, plan_limit, stream, result);
    if (message.disconnected) return {};
    auto& gen = message.gen;
    const auto& recipient = message.recipient;
    const auto& body = message.body;
    if (round == 0) {
      cached = gen.cached_tokens;
      prefill_ms = gen.prefill_ms;
    }
    decode_ms += gen.decode_ms;
    total_out += static_cast<int>(gen.out_ids.size());
    accepted += gen.spec_accepted;
    retries += gen.escapes;
    const bool stopped = !gen.out_ids.empty() && is_stop_token(gen.out_ids.back());
    std::printf("[HTTP] round=%d rec=%s tok=%zu cached=%d escapes=%d wait=%.0fms pre=%.0fms dec=%.0fms%s\n",
                round, recipient.c_str(), gen.out_ids.size(), gen.cached_tokens, gen.escapes,
                g_queue_wait_ms, gen.prefill_ms, gen.decode_ms, message.hit_budget ? " self_budget" : "");
    std::fflush(stdout);

    if (recipient == "user") {
      if (!tools && round > 0 && body.empty() && !gen.aborted_cycle) {
        // Some completions stop immediately after a forced handoff. Give
        // the model one bounded retry, charging the empty turn as well.
        if (!retried_empty && stopped && round + 1 < kMaxChatRounds && total_out < limit) {
          const auto retry = session.encode(
              "<|start|>system<|message|>Provide the final answer now.<|eot|><|start|>assistant to=user<|message|>", false);
          if (free_context() > static_cast<int>(gen.out_ids.size() + retry.size())) {
            ids.insert(ids.end(), gen.out_ids.begin(), gen.out_ids.end());
            ids.insert(ids.end(), retry.begin(), retry.end());
            routes = {{"user", {}}};
            retried_empty = true;
            ++retries;
            continue;
          }
        }
        throw std::runtime_error("Model produced no answer after reasoning");
      }
      append_text(result, false, body);
      if (gen.aborted_cycle) {
        if (!emit_text(stream, result, false, false, kCycleNotice)) return {};
        result.content.append(kCycleNotice);
      }
      if (stopped || gen.aborted_cycle) result.finish_reason = "stop";
      break;
    }

    if (recipient == "self" || recipient == "commentary") {
      const bool self = recipient == "self";
      append_text(result, self, body);
      if (self) self_budget -= static_cast<int>(gen.out_ids.size());
      if (message.hit_budget || (self && self_budget <= 0) || gen.aborted_cycle || !recent_bodies.insert(body).second)
        drop_planning_routes(routes);

      // Extend the exact token sequence, including any split BPE bytes. The
      // last sampled token is still pending in Engine::generate at handoff.
      ids.insert(ids.end(), gen.out_ids.begin(), gen.out_ids.end());
      if (!stopped) ids.push_back(STOP_EOM);
      if (gen.aborted_cycle) {
        ++retries;
        round_sampler.temp = std::max(round_sampler.temp, 0.45);
        round_sampler.penalty = std::max(round_sampler.penalty, 1.15);
        const auto feedback = session.encode(tools
            ? "<|start|>system<|message|>Stop repeating and proceed directly with a valid tool call or concise answer.<|eot|>"
            : "<|start|>system<|message|>Stop repeating and proceed directly with a concise answer.<|eot|>", false);
        if (free_context() >= static_cast<int>(feedback.size() + continuation.size()) + reserve)
          ids.insert(ids.end(), feedback.begin(), feedback.end());
      }
      ids.insert(ids.end(), continuation.begin(), continuation.end());
      continue;
    }

    if (!tools || recipient.empty()) break;
    auto retry_tool = [&](const char* feedback, bool keep_call) {
      if (round + 1 == kMaxChatRounds || limit - total_out < min_final) return false;
      const auto hint = session.encode(std::string("<|start|>system<|message|>") + feedback + "<|eot|>", false);
      const int extra = static_cast<int>(hint.size()) +
                        (keep_call ? static_cast<int>(gen.out_ids.size() + continuation.size()) : 0);
      if (free_context() < extra + min_final) return false;
      if (keep_call) ids.insert(ids.end(), gen.out_ids.begin(), gen.out_ids.end());
      else ids.resize(ids.size() - continuation.size());
      ids.insert(ids.end(), hint.begin(), hint.end());
      ids.insert(ids.end(), continuation.begin(), continuation.end());
      ++retries;
      return true;
    };

    std::string notice;
    if (gen.aborted_cycle) {
      if (tool_cyc_retries++ == 0 && retry_tool(
              "Your previous tool call repeated endlessly and was aborted. Write clean, non-repetitive content or try a simpler approach.", false)) {
        round_sampler.temp = std::max(round_sampler.temp, 0.50);
        round_sampler.penalty = std::max(round_sampler.penalty, 1.18);
        continue;
      }
      notice = "[Se interrumpió la llamada a '" + recipient + "' por repetición persistente.]";
    } else {
      try {
        auto call = parse_tool_call(recipient, body, *tools);
        const auto* fn = call.get("function");
        if (prev_tool_sig.empty() || canonical_tool_sig(recipient, fn->get("arguments")) != prev_tool_sig) {
          result.tool_call = std::move(call);
          result.finish_reason = "tool_calls";
          break;
        }
        ++dup_retries;
        if (dup_retries >= 2 && std::any_of(routes.begin(), routes.end(), [&](const auto& r) {
              return !r.is_planning && r.name != recipient;
            })) {
          std::erase_if(routes, [&](const auto& r) { return r.name == recipient; });
        }
        if (retry_tool(dup_retries == 1
            ? "That exact tool call with identical arguments was already executed in the previous turn. Do not repeat it; choose a different command or arguments, or answer the user directly."
            : "Stop repeating that tool call. Respond directly to the user with what you know so far.", true)) continue;
        notice = "[Se detuvo un bucle de llamadas repetidas a herramientas.]";
      } catch (const std::exception&) {
        if (++format_retries <= 2 && retry_tool(
            "Invalid tool call format. Use the declared tool name and <atem:function_calls> format.", false)) continue;
        notice = kToolFormatError;
      }
    }
    if (!emit_text(stream, result, false, true, notice)) return {};
    append_text(result, false, notice);
    if (stopped || gen.aborted_cycle) result.finish_reason = "stop";
    break;
  }
  result.usage = build_usage(prompt_tokens, total_out, prefill_ms, decode_ms, cached, retries, accepted, sampler.active());
  return result;
}

} // namespace rdna4
