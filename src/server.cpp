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
    case 417: return "Expectation Failed";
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

  bool read_line(std::string& out, size_t max_len) {
    out.clear();
    for (;;) {
      if (pos_ == buf_.size() && !fill()) return false;
      const auto nl = buf_.find('\n', pos_);
      const size_t n = (nl == buf_.npos ? buf_.size() : nl) - pos_;
      if (out.size() + n > max_len + 1) {
        too_long = true;
        return false;
      }
      out.append(buf_, pos_, n);
      pos_ += n;
      if (nl == buf_.npos) continue;
      ++pos_;
      // Strip CR only after joining fragments. It may be in the prior recv.
      if (out.empty() || out.back() != '\r') return false;
      out.pop_back();
      return out.find('\r') == out.npos;
    }
  }
  bool too_long = false;

  bool read_exact(size_t n, std::string& out) {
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

bool header_token(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
    return std::isalnum(c) || std::string_view("!#$%&'*+-.^_\x60|~").find(c) != std::string_view::npos;
  });
}

bool parse_header(std::string_view line, std::string& key, std::string& value) {
  const auto colon = line.find(':');
  if (colon == line.npos || !header_token(line.substr(0, colon))) return false;
  auto raw = line.substr(colon + 1);
  for (unsigned char c : raw) if ((c < 32 && c != '\t') || c == 127) return false;
  key = ascii_lower(line.substr(0, colon));
  value = trim_ows(raw);
  return true;
}

// Exactly one request per connection. All final responses declare Connection: close.
int read_http_request(SOCKET sock, HttpRequest& req, std::string& err_msg) {
  SocketReader reader(sock);
  auto fail = [&](int code, const char* why) { err_msg = why; return code; };
  std::string line, key, value;
  auto bad_header = [&] {
    return reader.too_long ? fail(431, "Request headers too large") : fail(400, "Malformed HTTP header");
  };
  if (!reader.read_line(line, kMaxHeaderBytes)) return bad_header();
  size_t bytes = line.size() + 2;
  const auto first = line.find(' ');
  const auto last = line.rfind(' ');
  if (first == line.npos || last <= first + 1 || !header_token(std::string_view(line).substr(0, first)) ||
      (line.substr(last + 1) != "HTTP/1.1" && line.substr(last + 1) != "HTTP/1.0"))
    return fail(400, "Malformed request line");
  req.method = line.substr(0, first);
  auto target = std::string_view(line).substr(first + 1, last - first - 1);
  if (!target.starts_with('/') || std::any_of(target.begin(), target.end(), [](unsigned char c) {
        return c <= 32 || c == 127;
      })) return fail(400, "Invalid request target");
  req.path = target.substr(0, target.find('?'));

  for (;;) {
    if (!reader.read_line(line, kMaxHeaderBytes)) return bad_header();
    if ((bytes += line.size() + 2) > kMaxHeaderBytes) return fail(431, "Request headers too large");
    if (line.empty()) break;
    if (!parse_header(line, key, value)) return bad_header();
    if ((key == "content-length" || key == "transfer-encoding" || key == "expect" ||
         key == "host" || key == "origin") && req.headers.contains(key))
      return fail(400, "Duplicate HTTP header");
    req.headers[key] = value;
  }
  const auto te = req.headers.find("transfer-encoding");
  const auto cl = req.headers.find("content-length");
  const bool chunked = te != req.headers.end();
  size_t length = 0;
  if (chunked && (cl != req.headers.end() || ascii_lower(te->second) != "chunked"))
    return fail(400, "Ambiguous or unsupported transfer encoding");
  if (cl != req.headers.end() && !parse_dec_size(cl->second, length))
    return fail(400, "Invalid Content-Length");
  if (length > kMaxBodyBytes) return fail(413, "Request body exceeds 16 MiB limit");
  if (!chunked && cl == req.headers.end() && req.method == "POST") return fail(411, "Missing request length");
  if (auto it = req.headers.find("expect"); it != req.headers.end()) {
    if (ascii_lower(it->second) != "100-continue") return fail(417, "Unsupported expectation");
    if (!send_all(sock, "HTTP/1.1 100 Continue\r\n\r\n")) return -1;
  }
  if (!chunked) {
    req.body.reserve(length);
    return reader.read_exact(length, req.body) ? 0 : fail(400, "Truncated request body");
  }
  for (;;) {
    if (!reader.read_line(line, 4096) || !parse_hex_size(line, length))
      return fail(400, "Malformed chunk size");
    if (!length) break;
    if (length > kMaxBodyBytes - req.body.size()) return fail(413, "Request body exceeds 16 MiB limit");
    if (!reader.read_exact(length, req.body)) return fail(400, "Truncated chunk data");
    if (!reader.read_line(line, 0) || !line.empty()) return fail(400, "Malformed chunk terminator");
  }
  for (;;) {
    if (!reader.read_line(line, 4096)) return fail(400, "Incomplete chunk trailers");
    if (line.empty()) return 0;
    if ((bytes += line.size() + 2) > kMaxHeaderBytes) return fail(431, "Request headers too large");
    if (!parse_header(line, key, value) || key == "content-length" || key == "transfer-encoding")
      return fail(400, "Malformed chunk trailer");
  }
}

// Allow local browser clients without exposing the unauthenticated API to
// arbitrary web origins. Origin must contain only a loopback host and optional port.
bool loopback_origin(std::string_view origin) {
  if (origin.starts_with("http://")) origin.remove_prefix(7);
  else if (origin.starts_with("https://")) origin.remove_prefix(8);
  else return false;
  for (std::string_view host : {"localhost", "127.0.0.1", "[::1]"}) {
    if (!origin.starts_with(host)) continue;
    const auto tail = origin.substr(host.size());
    size_t port = 0;
    return tail.empty() || (tail.starts_with(':') && parse_dec_size(tail.substr(1), port) &&
                             port > 0 && port <= 65535 && tail.find_first_of(" \t") == tail.npos);
  }
  return false;
}

// Called on model progress, including non-streaming prefill and private tokens.
// Winsock reports both FIN and reset as readable. Never block on a live socket.
bool peer_disconnected(SOCKET client) {
  fd_set read{};
  FD_SET(client, &read);
  timeval immediate{};
  const int ready = ::select(0, &read, nullptr, nullptr, &immediate);
  if (ready <= 0) return ready == SOCKET_ERROR;
  char byte;
  return ::recv(client, &byte, 1, MSG_PEEK) <= 0;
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
  int64_t limit = 0;
  for (auto key : {"max_tokens", "max_completion_tokens"}) {
    const auto* v = req.get(key);
    if (!v || v->is_null()) continue;
    if (!v->is_int() || v->as_int() <= 0)
      throw std::invalid_argument(std::string(key) + " must be a positive integer");
    if (limit && limit != v->as_int()) throw std::invalid_argument("Conflicting completion limits");
    limit = v->as_int();
  }
  return limit ? static_cast<int>(std::min<int64_t>(limit, default_max)) : default_max;
}

const json::Value* request_tools(const json::Value& req) {
  const auto* tools = req.get("tools");
  return tools && tools->is_array() && !tools->empty() ? tools : nullptr;
}

void validate_options(const json::Value& req) {
  for (const auto key : {"stream", "parallel_tool_calls"})
    if (auto* v = req.get(key); v && !v->is_null() && !v->is_bool())
      throw std::invalid_argument(std::string(key) + " must be a boolean");
  if (auto* v = req.get("stream_options"); v && !v->is_null()) {
    const auto* include = v->get("include_usage");
    if (!v->is_object() || (include && !include->is_bool()))
      throw std::invalid_argument("Invalid stream_options.include_usage");
  }
  if (auto* v = req.get("tools"); v && !v->is_null() && !v->is_array())
    throw std::invalid_argument("Expected tools array");
  if (auto* v = req.get("tool_choice"); v && !v->is_null()) {
    if (v->is_object() && v->get_str("type", "function") != "function")
      throw std::invalid_argument("Expected function tool_choice");
    if (!request_tools(req) && !(v->is_string() && (v->as_string() == "auto" || v->as_string() == "none")))
      throw std::invalid_argument("tool_choice requires tools");
  }
  if (auto* v = req.get("response_format"); v && !v->is_null()) {
    const auto type = v->get_str("type");
    const auto* spec = v->get("json_schema");
    const auto* schema = spec ? spec->get("schema") : nullptr;
    if (type != "text" && type != "json_object" && !(type == "json_schema" && schema && schema->is_object()))
      throw std::invalid_argument("Invalid response_format or missing json_schema.schema");
  }
}

// KMP state is shared by streaming and buffered replies. The longest active
// prefix is the only suffix that cannot yet be sent, even for overlapping stops.
class Stops {
  struct Pattern {
    std::string_view text;
    std::vector<size_t> fallback;
    size_t matched = 0;
  };
  std::vector<Pattern> patterns;
public:
  explicit Stops(const json::Value* stop) {
    if (!stop || stop->is_null()) return;
    auto add = [&](const json::Value& v) {
      if (!v.is_string() || v.empty() || v.size() > 65536)
        throw std::invalid_argument("Expected a nonempty stop string of at most 65536 bytes");
      const auto& s = v.as_string();
      auto& p = patterns.emplace_back(s, std::vector<size_t>(s.size()));
      for (size_t i = 1, n = 0; i < s.size(); ++i) {
        while (n && s[i] != s[n]) n = p.fallback[n-1];
        if (s[i] == s[n]) ++n;
        p.fallback[i] = n;
      }
    };
    if (stop->is_array()) {
      if (stop->size() > 4) throw std::invalid_argument("At most four stop strings are supported");
      for (const auto& v : stop->as_array()) add(v);
    } else add(*stop);
  }
  void reset() { for (auto& p : patterns) p.matched = 0; }
  bool empty() const { return patterns.empty(); }
  bool scan(std::string& body, size_t start, size_t& safe) {
    safe = body.size();
    if (patterns.empty()) return false;
    for (size_t i = start; i < body.size(); ++i) {
      size_t longest = 0;
      for (auto& p : patterns) {
        auto& n = p.matched;
        while (n && body[i] != p.text[n]) n = p.fallback[n-1];
        if (body[i] == p.text[n] && ++n == p.text.size()) longest = std::max(longest, n);
      }
      if (longest) {
        safe = i + 1 - longest;
        body.resize(safe);
        return true;
      }
    }
    for (const auto& p : patterns) safe = std::min(safe, body.size() - p.matched);
    return false;
  }
};

struct RouteEntry {
  std::string name;
  std::vector<int> ids;
  bool is_planning = false;
};

constexpr int final_reserve(int remaining) {
  return std::min(2048, std::max(512, remaining / 4));
}

int self_token_budget(std::string_view level, int remaining) {
  if (level == "off") return 0;
  int ceiling = 8192;
  if (level == "low") ceiling = 1024;
  else if (level == "medium") ceiling = 2048;
  else if (level == "xhigh") ceiling = 12288;
  return std::min(ceiling, std::max(512, remaining - final_reserve(remaining)));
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
  void handle_chat_completions(std::string_view body, const HttpWrite& client, bool inkling_prefill,
                               std::function<bool()> disconnected = {});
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
  if (port < 0 || (!port && !impl_->cb.on_listen) || port > 65535) {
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
  if (impl_->cb.on_listen) {
    sockaddr_storage address{};
    int len = sizeof(address);
    if (::getsockname(ls, reinterpret_cast<sockaddr*>(&address), &len) == SOCKET_ERROR) {
      if (err) *err = format_wsa_error("getsockname failed", ::WSAGetLastError());
      impl_->stop();
      return false;
    }
    impl_->cb.on_listen(ntohs(address.ss_family == AF_INET ?
        reinterpret_cast<sockaddr_in*>(&address)->sin_port : reinterpret_cast<sockaddr_in6*>(&address)->sin6_port));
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

    try {
      std::thread([this, client]() {
        try { impl_->handle_connection(client); }
        catch (const std::exception& e) { std::fprintf(stderr, "[HTTP] worker: %s\n", e.what()); }
      }).detach();
    } catch (const std::system_error&) {
      std::scoped_lock lock(impl_->sock_mu, impl_->worker_mu);
      impl_->client_socks.erase(client);
      ::closesocket(client);
      --impl_->active_workers;
      impl_->worker_cv.notify_all();
    }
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
  ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rcv_timeout_ms), sizeof(rcv_timeout_ms));

  HttpRequest req;
  std::string err_msg;
  int rc = read_http_request(client, req, err_msg);
  if (rc < 0) return;
  const auto origin = req.headers.find("origin");
  const bool cors = origin != req.headers.end() && loopback_origin(origin->second);
  const HttpWrite write = [&](std::string_view data) {
    if (cors && data.starts_with("HTTP/1.1 ")) {
      auto hdr = std::string(data);
      hdr.insert(hdr.find("\r\n"), "\r\nVary: Origin\r\nAccess-Control-Allow-Origin: " + origin->second);
      return send_all(client, hdr);
    }
    return send_all(client, data);
  };
  if (rc > 0) {
    send_error_json(write, rc, err_msg);
    return;
  }

  if (req.method == "OPTIONS" && (req.path == "/health" || req.path == "/v1/models" ||
                                  req.path == "/v1/chat/completions")) {
    write("HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
          "Access-Control-Allow-Headers: Content-Type, Authorization, X-Inkling-Prefill\r\n"
          "Connection: close\r\n\r\n");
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
    handle_chat_completions(req.body, write, header != req.headers.end() && header->second == "1",
                            [this, client] { return !running.load() || peer_disconnected(client); });
    return;
  }

  send_error_json(write, 404, "Not found");
}

void HttpServer::chat_completions(std::string_view body, const HttpWrite& write, bool inkling_prefill) {
  impl_->handle_chat_completions(body, write, inkling_prefill);
}

void HttpServer::Impl::handle_chat_completions(std::string_view body, const HttpWrite& client, bool inkling_prefill,
                                               std::function<bool()> disconnected) {
  g_stream_open = false;
  g_queue_wait_ms = 0.0;
  if (body.size() > kMaxBodyBytes) {
    send_error_json(client, 413, "Request body exceeds 16 MiB limit");
    return;
  }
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

  int limit;
  SamplerParams sampler;
  try {
    validate_options(req);
    limit = resolve_max_tokens(req, model->max_output_tokens);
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
  const auto* options = req.get("stream_options");
  const bool explicit_usage = options && options->contains("include_usage");
  const bool usage_frame = explicit_usage && options->get_bool("include_usage");
  if (stream && usage_frame) base.set("usage", nullptr);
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
    events.disconnected = std::move(disconnected);
    if (events.disconnected && events.disconnected()) return;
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
          if (events.disconnected && events.disconnected()) return;
          EncodedPrompt prompt;
          if (!prepare_prompt(client, session, *model, req, images, request_tools(req) != nullptr, prompt)) return;
          result = generate_chat(session, std::move(prompt), req, model->context_length, limit, sampler, events);
        }, error)) {
      fail(500, error.c_str());
      return;
    }
    if (broken || result.usage.is_null()) return;
    record_usage(model->id, result.usage);

    const bool has_call = !result.tool_calls.empty();
    json::Value message = json::Value::object();
    if (has_call) {
      if (stream) {
        for (size_t i = 0; i < result.tool_calls.size(); ++i)
          result.tool_calls[i].set("index", static_cast<int>(i));
      }
      message.set("tool_calls", std::move(result.tool_calls));
    }
    if (stream) {
      if (has_call && !events.on_delta(message)) return;
      // Preserve the legacy finish-frame usage when the client sends no option.
      if (!send_sse_chunk(client, base, json::Value::object(), result.finish_reason,
                          explicit_usage ? nullptr : &result.usage)) return;
      if (usage_frame) {
        auto pkt = base;
        pkt.set("object", "chat.completion.chunk");
        pkt.set("choices", json::Value::array());
        pkt.set("usage", std::move(result.usage));
        if (!client("data: " + json::dumps_compact(pkt) + "\n\n")) return;
      }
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
    std::unordered_set<std::string> declared;
    for (const auto& name : names) {
      if (name == "user" || name == "self" || name == "commentary" ||
          name != esc_header(name) || name.find('\0') != name.npos || !declared.insert(name).second)
        throw std::invalid_argument("Reserved, unsafe or duplicate tool name");
    }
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
    const auto* format = req.get("response_format");
    if (allow_commentary && (!format || format->get_str("type", "text") == "text"))
      outputs.push_back("commentary");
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
  bool hit_stop = false;
  bool invalid_tool_bytes = false;
  bool disconnected = false;
};

// Match the constrained header by ID. Only decode body bytes, once per new
// streaming token, even for long reasoning rounds. The token vector is also
// the source of truth after a speculative rewind.
RoundResult generate_round(ModelSession& session, GenRequest request, const std::vector<RouteEntry>& routes,
                           int self_limit, int planning_limit, const ChatStream& stream,
                           const ChatResult& prior, Stops& stops, bool structured) {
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
  size_t sent = 0, published = 0;
  bool invalid_utf8 = false;
  auto decode_pending = [&] {
    const size_t bytes = pending.size();
    auto text = take_complete_utf8(pending);
    // An unfinished character stays in pending. Bytes discarded by the
    // decoder are malformed. A speculative rewind can still remove them.
    if (text.size() + pending.size() != bytes) invalid_utf8 = true;
    return text;
  };
  stops.reset();
  auto disconnected = [&] {
    if (stream.disconnected && stream.disconnected()) result.disconnected = true;
    return result.disconnected;
  };
  if (request.on_prefill || stream.disconnected) {
    auto progress = std::move(request.on_prefill);
    request.on_prefill = [&, progress](int n, int total, int cached, int computed, double ms) {
      if (disconnected() || (progress && !progress(n, total, cached, computed, ms)))
        result.disconnected = true;
      return !result.disconnected;
    };
  }
  auto visible = [&] { return selected && (selected->is_planning || selected->name == "user"); };
  auto publish = [&](size_t safe) {
    if (invalid_utf8 || !stream.on_delta || safe <= sent || (structured && selected->name == "user")) return;
    if (!emit_text(stream, prior, selected->name == "self", sent == 0, result.body.substr(sent, safe - sent)))
      result.disconnected = true;
    sent = safe;
    published = observed.size();
  };
  auto consume = [&](std::string bytes) {
    pending.append(bytes);
    const auto start = result.body.size();
    result.body.append(decode_pending());
    size_t safe = result.body.size();
    // The client's stops apply to visible answers and updates, never to
    // private reasoning or the contents of an executable tool argument.
    if (selected->name != "self") result.hit_stop = stops.scan(result.body, start, safe);
    publish(safe);
  };
  if (stream.on_delta) request.published_tokens = [&] { return published; };
  request.on_rewind = [&](size_t keep) {
    if (keep > observed.size() || keep < published) throw std::runtime_error("Invalid stream rewind");
    observed.resize(keep);
    selected = match(observed);
    pending.clear();
    invalid_utf8 = false;
    result.body.clear();
    stops.reset();
    if (visible() && (stream.on_delta || !stops.empty()))
      consume(session.decode({observed.begin() + selected->ids.size(), observed.end()}, true));
  };
  request.on_token = [&](int token) {
    if (disconnected()) return false;
    observed.push_back(token);
    if (!selected) {
      selected = match(observed);
      return true;
    }
    if (is_stop_token(token)) return true;
    // Skipping a second header token would concatenate the next recipient's
    // private bytes into this one. Fail at the boundary before decoding them.
    if (token == kStartToken || token == kMessageToken) return false;
    const bool self = selected->name == "self";
    if (visible()) {
      if (stream.on_delta || !stops.empty()) consume(session.decode({token}, true));
    } else if (stream.on_delta && !stream.on_delta(json::Value::object())) {
      result.disconnected = true;
    }
    if (result.disconnected || result.hit_stop) return false;
    if (selected->is_planning && static_cast<int>(observed.size()) >= (self ? self_limit : planning_limit)) {
      result.hit_budget = true;
      return false;
    }
    return true;
  };
  result.gen = session.generate(std::move(request));
  if (disconnected()) return result;
  const auto& ids = result.gen.out_ids;
  selected = match(ids);
  if (selected) {
    if (ids.size() > selected->ids.size() && (ids.back() == kStartToken || ids.back() == kMessageToken))
      throw std::runtime_error("Unexpected recipient marker in generated body");
    result.recipient = selected->name;
    if (visible() && (stream.on_delta || !stops.empty())) {
      if (ids != observed) throw std::runtime_error("Generation diverged from streamed tokens");
    } else {
      const auto begin = ids.begin() + selected->ids.size();
      const auto end = ids.end() - (begin != ids.end() && is_stop_token(ids.back()));
      std::vector<int> body_ids(begin, end);
      pending = session.decode(body_ids, true);
      result.body = decode_pending();
      if (!visible()) result.invalid_tool_bytes = result.body != session.decode(body_ids, false);
    }
    if (visible()) {
      if (invalid_utf8 || (selected->name == "user" && !pending.empty() &&
                           !ids.empty() && is_stop_token(ids.back())))
        throw std::runtime_error("Invalid UTF-8 in generated text");
      // A proper prefix at a natural end is literal text, not a complete stop.
      publish(result.body.size());
    }
  }
  return result;
}

} // namespace

ChatResult generate_chat(ModelSession& session, EncodedPrompt prompt, const json::Value& req,
                         int context_length, int limit, const SamplerParams& sampler,
                         const ChatStream& stream) {
  const auto* tools = request_tools(req);
  const auto level = effort(req);
  const auto* format = req.get("response_format");
  const bool structured = format && format->get_str("type", "text") != "text";
  Stops stops(req.get("stop"));
  auto routes = make_routes(session, req, tools, level);
  auto& ids = prompt.ids;
  const auto continuation = session.encode(tools ? "<|start|>assistant to" : "<|start|>assistant", false);
  auto free_context = [&] { return context_length - static_cast<int>(ids.size()); };

  // A tiny max_tokens can be smaller than the user header itself. Put that
  // deterministic header in the prompt so even max_tokens=1 can return text.
  if (routes.front().name == "user" && limit <= static_cast<int>(routes.front().ids.size())) {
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
  // Fix the reserve once so later planning turns cannot spend it down.
  int reserve = std::max(min_final + 3, std::min(final_reserve(initial), initial - self_budget));
  // The small-budget fallback for one visible character cannot even hold
  // the ATEM envelope. Protect a short, single-parameter call as well.
  if (tools && req.get_str("tool_choice") != "none")
    reserve = std::max(reserve, std::clamp(initial / 4, 64, 512));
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
    if (stream.disconnected && stream.disconnected()) return {};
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
    if (routes.empty()) throw std::runtime_error("No remaining space for a final recipient");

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
    auto message = generate_round(session, std::move(request), routes, self_limit, plan_limit, stream, result, stops,
                                  structured);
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

    if (structured && recipient == "user" && (!body.empty() || message.hit_stop || gen.aborted_cycle)) {
      // Never publish a successful JSON response with prose or a cycle notice.
      // Preserve partial output only with an explicit length finish.
      if (gen.aborted_cycle) throw std::runtime_error("Repetition interrupted structured output");
      if (stopped || message.hit_stop) {
        json::Value parsed;
        const auto* spec = format->get("json_schema");
        const auto* schema = spec ? spec->get("schema") : nullptr;
        if (!json::try_parse(body, parsed) ||
            ((format->get_str("type") == "json_object" || (schema && schema->get_str("type") == "object"))
              && !parsed.is_object())) throw std::runtime_error("Model returned invalid structured JSON");
        if (auto* required = schema ? schema->get("required") : nullptr; required && required->is_array()) {
          for (const auto& key : required->as_array())
            if (key.is_string() && !parsed.contains(key.as_string()))
              throw std::runtime_error("Missing required JSON property");
        }
      }
      if (!emit_text(stream, result, false, true, body)) return {};
    }
    if (message.hit_stop) {
      append_text(result, false, body);
      result.finish_reason = "stop";
      break;
    }
    if (recipient == "user") {
      if (body.empty() && !gen.aborted_cycle) {
        // Some completions stop immediately after a forced handoff. Give
        // the model one bounded retry, charging the empty turn as well.
        if (!retried_empty && !routes.front().ids.empty() && stopped &&
            round + 1 < kMaxChatRounds && total_out < limit) {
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
        throw std::runtime_error("Model produced no usable answer");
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

    if (!tools || recipient.empty()) throw std::runtime_error("Incomplete recipient header");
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
    if (!stopped && !gen.aborted_cycle) {
      // Even a syntactically complete prefix is unsafe without the terminator.
      notice = kToolFormatError;
    } else if (gen.aborted_cycle) {
      if (tool_cyc_retries++ == 0 && retry_tool(
              "Your previous tool call repeated endlessly and was aborted. Write clean, non-repetitive content or try a simpler approach.", false)) {
        round_sampler.temp = std::max(round_sampler.temp, 0.50);
        round_sampler.penalty = std::max(round_sampler.penalty, 1.18);
        continue;
      }
      notice = "[Se interrumpió la llamada a '" + recipient + "' por repetición persistente.]";
    } else {
      try {
        if (message.invalid_tool_bytes) throw std::runtime_error("Invalid tool argument bytes");
        auto call = parse_tool_call(recipient, body, *tools);
        const auto* fn = call.get("function");
        if (prev_tool_sig.empty() || canonical_tool_sig(recipient, fn->get("arguments")) != prev_tool_sig) {
          result.tool_calls.push_back(std::move(call));
          result.finish_reason = "tool_calls";
          if (gen.out_ids.back() != STOP_EOM || !req.get_bool("parallel_tool_calls", true)) break;
          // Native parallel calls use one EOM-delimited message per tool.
          // The next message must be a declared tool, never another user reply.
          std::erase_if(routes, [](const RouteEntry& r) { return r.is_planning || r.name == "user"; });
          ids.insert(ids.end(), gen.out_ids.begin(), gen.out_ids.end());
          if (round + 1 >= kMaxChatRounds || !std::any_of(routes.begin(), routes.end(), [&](const auto& r) {
                const int header = static_cast<int>(r.ids.size());
                return limit - total_out > header && free_context() > header + static_cast<int>(continuation.size());
              })) {
            result.tool_calls.clear();
            result.finish_reason = "length";
            if (!emit_text(stream, result, false, true, kToolFormatError)) return {};
            append_text(result, false, kToolFormatError);
            break;
          }
          ids.insert(ids.end(), continuation.begin(), continuation.end());
          continue;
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
    result.tool_calls.clear();
    result.finish_reason = "length";
    if (!emit_text(stream, result, false, true, notice)) return {};
    append_text(result, false, notice);
    if (stopped || gen.aborted_cycle) result.finish_reason = "stop";
    break;
  }
  result.usage = build_usage(prompt_tokens, total_out, prefill_ms, decode_ms, cached, retries, accepted, sampler.active());
  return result;
}

} // namespace rdna4
