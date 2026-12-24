// cpp/HybridHttpServer.cpp
#include "HybridHttpServer.hpp"
#include "JsonEscape.hpp"
#include <atomic>
#include <cctype>
#include <iostream>
#include <mutex>
#include <unordered_map>
#include <vector>

// 用于 TCP 探测的 socket 头文件
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

extern "C" {
#include "rn_http_server.h"
}

#ifdef __APPLE__
#include "RNHttpServerBackgroundTask.h"
#endif

namespace margelo::nitro::http_server {

using namespace margelo::nitro;

// 定义回调函数类型别名
using HandlerType = std::function<std::shared_ptr<Promise<
    std::variant<HttpResponse, std::shared_ptr<Promise<HttpResponse>>>>>(
    const HttpRequest &)>;

// 全局管理器：存储回调函数和服务器实例
struct ServerContext {
  HandlerType handler;
  std::mutex mutex;
};

static ServerContext *g_serverContext = nullptr;
static std::mutex g_contextMutex;
// Serializes native start/stop transitions so an older stop() cannot clear
// g_serverContext->handler after a newer start() has already installed one.
// Lock order: always acquire g_lifecycleMutex before g_contextMutex.
static std::mutex g_lifecycleMutex;

// ==================== iOS 后台任务管理 ====================
static std::atomic<bool> g_serverRunning{false};
static std::atomic<int> g_serverPort{0};
static bool g_lifecycleRegistered = false;

// 通过 TCP connect 探测服务器是否真的在监听
static bool probe_server_alive(int port) {
  if (port <= 0) return false;

  int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) return false;

  // 设为非阻塞，配合超时控制
  fcntl(sock, F_SETFL, O_NONBLOCK);

  struct sockaddr_in addr;
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

  int ret = connect(sock, reinterpret_cast<struct sockaddr *>(&addr),
                    sizeof(addr));

  bool alive = false;
  if (ret == 0) {
    // 立即连接成功（几乎不可能，但处理一下）
    alive = true;
  } else if (errno == EINPROGRESS) {
    // 非阻塞 connect 正常路径：用 select 等 200ms
    fd_set fdset;
    FD_ZERO(&fdset);
    FD_SET(sock, &fdset);

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 200000; // 200ms 超时

    ret = select(sock + 1, nullptr, &fdset, nullptr, &tv);
    if (ret > 0) {
      // socket 可写，检查是否有错误
      int error = 0;
      socklen_t len = sizeof(error);
      getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &len);
      alive = (error == 0);
    }
    // ret == 0: 超时，服务器未响应 → alive = false
    // ret < 0: select 出错 → alive = false
  }
  // errno != EINPROGRESS: 连接立即失败（如 ECONNREFUSED） → alive = false

  close(sock);
  return alive;
}

#ifdef __APPLE__
static void on_ios_enter_background() {
  // beginBackgroundTask 已在 RNHttpServerBackgroundTask.mm 中自动启动
}

static void on_ios_enter_foreground() {
  // App 回到前台，用 TCP 探测决定服务器是否还活着，不盲目标记死亡
  // isRunning() 内部会调用 probe_server_alive()
}
#endif

static void register_lifecycle_callbacks_if_needed() {
#ifdef __APPLE__
  if (!g_lifecycleRegistered) {
    rn_http_register_lifecycle_callbacks(
        on_ios_enter_background,
        on_ios_enter_foreground
    );
    g_lifecycleRegistered = true;
  }
#endif
}

// 辅助函数：序列化 headers 为 JSON 字符串
static std::string serializeHeaders(
    const std::optional<std::unordered_map<std::string, std::string>>
        &headers) {
  if (!headers.has_value() || headers.value().empty()) {
    return "{}";
  }

  const auto &h = headers.value();

  // 预分配：按「多数 header 无需转义」估（×2 给少量转义留余量）。估小了只是
  // 多一次 realloc，不影响正确性。
  std::size_t estimate = 2; // "{}"
  for (const auto &[key, value] : h) {
    estimate += key.size() * 2 + value.size() * 2 + 8;
  }

  std::string json;
  json.reserve(estimate);
  json += '{';
  bool first = true;
  for (const auto &[key, value] : h) {
    if (!first)
      json += ',';
    first = false;

    // JSON 字符串转义（引号、反斜杠，**以及控制字符**）。
    // 控制字符必须转义：JSON 字符串里不允许裸控制字符（RFC 8259 §7），
    // 漏掉的话整段 headers JSON 会被 Rust 侧 serde_json 拒收 →
    // 这一次响应的所有响应头被静默丢弃。详见 JsonEscape.hpp。
    //
    // 逐段 append 而不是 `json += A + B + C + D`：后者每个 header 会构造
    // 约 5 个临时 std::string（各一次堆分配），是响应关键路径上的纯开销。
    json += '"';
    json += rn_http_server_json::escapeJsonString(key);
    json += "\":\"";
    json += rn_http_server_json::escapeJsonString(value);
    json += '"';
  }
  json += '}';
  return json;
}

// 辅助函数：从 HttpResponse 提取数据并发送 HTTP 响应
// 警告：此函数在回调路径中调用，可能在非 JS 线程上执行
// 因此 **不能** 访问 ArrayBuffer（binaryBody），否则会导致内存损坏
static void extractAndSendResponse(const std::string &requestId,
                                   const HttpResponse &response) {
  int statusCode = static_cast<int>(response.statusCode);

  // 序列化 headers
  std::string headersJson = serializeHeaders(response.headers);

  // 仅使用字符串 body
  std::string bodyStr;
  if (response.body.has_value()) {
    bodyStr = response.body.value();
  }

  const char *body = "";
  size_t bodyLen = 0;

  if (!bodyStr.empty()) {
    body = bodyStr.c_str();
    bodyLen = bodyStr.length();
  }

  // std::cout << "[HTTP Server] Sending response for request: " << requestId
  //           << ", status: " << statusCode << ", headers: " << headersJson
  //           << ", body length: " << bodyLen << std::endl;

  // 直接发送响应（send_response 内部会将数据复制到 Rust）
  send_response(requestId.c_str(), statusCode, headersJson.c_str(), body,
                static_cast<int>(bodyLen));
}

// C 回调函数：从 Rust 服务器调用
static void c_request_callback(::HttpRequest *cRequest) {
  if (!cRequest) {
    return;
  }

  std::string requestId;
  if (cRequest->request_id) {
    requestId = std::string(cRequest->request_id);
  }

  HandlerType handler;
  {
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (!g_serverContext || !g_serverContext->handler) {
      if (!requestId.empty()) {
        HttpResponse errorResp;
        errorResp.statusCode = 503;
        errorResp.body = "Service Unavailable: server handler is not available";
        extractAndSendResponse(requestId, errorResp);
      }
      free_http_request(cRequest);
      return;
    }
    handler = g_serverContext->handler;
  }

  bool responseScheduled = false;
  try {
    // 转换 C 结构体到 C++ 结构体
    HttpRequest request;
    request.requestId = requestId;

    if (cRequest->method) {
      request.method = std::string(cRequest->method);
    }

    if (cRequest->path) {
      request.path = std::string(cRequest->path);
    }

    // Parse headers JSON
    request.headers = std::unordered_map<std::string, std::string>();
    if (cRequest->headers_json && strlen(cRequest->headers_json) > 0) {
      std::string jsonStr(cRequest->headers_json);

      // Simple JSON parser for headers (assumes well-formed JSON object)
      // Format: {"key1":"value1","key2":"value2"}
      if (jsonStr.length() >= 2 && jsonStr[0] == '{' &&
          jsonStr[jsonStr.length() - 1] == '}') {
        size_t pos = 1; // Skip opening '{'

        while (pos < jsonStr.length() - 1) {
          // Skip whitespace
          // 必须转 unsigned char：std::isspace 的参数要求可表示为 unsigned char
          // 或 EOF，直接传 signed char 在字节 ≥ 0x80 时是 UB
          // （arm64/x86 macOS 上 char 是 signed，会变成负数）
          while (pos < jsonStr.length() &&
                 std::isspace(static_cast<unsigned char>(jsonStr[pos])))
            pos++;

          if (pos >= jsonStr.length() - 1 || jsonStr[pos] == '}')
            break;

          // Parse key
          if (jsonStr[pos] != '"')
            break; // Expect quoted key
          pos++;   // Skip opening quote

          size_t keyStart = pos;
          while (pos < jsonStr.length() && jsonStr[pos] != '"') {
            if (jsonStr[pos] == '\\' && pos + 1 < jsonStr.length()) {
              pos += 2; // Skip escaped character
            } else {
              pos++;
            }
          }

          if (pos >= jsonStr.length())
            break;
          std::string key = jsonStr.substr(keyStart, pos - keyStart);
          pos++; // Skip closing quote

          // Skip whitespace and colon
          while (pos < jsonStr.length() &&
                 (std::isspace(static_cast<unsigned char>(jsonStr[pos])) ||
                  jsonStr[pos] == ':'))
            pos++;

          // Parse value
          if (pos >= jsonStr.length() || jsonStr[pos] != '"')
            break; // Expect quoted value
          pos++;   // Skip opening quote

          size_t valueStart = pos;
          while (pos < jsonStr.length() && jsonStr[pos] != '"') {
            if (jsonStr[pos] == '\\' && pos + 1 < jsonStr.length()) {
              pos += 2; // Skip escaped character
            } else {
              pos++;
            }
          }

          if (pos >= jsonStr.length())
            break;
          std::string value = jsonStr.substr(valueStart, pos - valueStart);
          pos++; // Skip closing quote

          // Unescape common JSON escape sequences
          // 还原转义序列。与序列化侧（escapeJsonString）必须对称：
          // 原来这里只处理 \" \\ \/ \n \t，漏了 \r \b \f 与 \uXXXX ——
          // 那些转义会被原样留成字面字符（静默值错）。详见 JsonEscape.hpp。
          request.headers[rn_http_server_json::unescapeJsonString(key)] =
              rn_http_server_json::unescapeJsonString(value);

          // Skip whitespace and comma
          while (pos < jsonStr.length() &&
                 (std::isspace(static_cast<unsigned char>(jsonStr[pos])) ||
                  jsonStr[pos] == ','))
            pos++;
        }
      }
    }

    // Set body - check if this is a buffer upload request
    // Buffer upload requests have X-Upload-Filename header set by the plugin
    bool isBufferUpload = false;
    if (request.headers.find("x-upload-filename") != request.headers.end()) {
      isBufferUpload = true;
    }

    if (cRequest->body && cRequest->body_len > 0) {
      if (isBufferUpload) {
        // For buffer upload, create an ArrayBuffer to hold the binary data
        // Use ArrayBuffer::copy to safely copy the data
        size_t size = static_cast<size_t>(cRequest->body_len);
        auto buffer = ArrayBuffer::copy(
            reinterpret_cast<const uint8_t *>(cRequest->body), size);
        request.binaryBody = buffer;

        // std::cout
        //     << "[HTTP Server] Buffer upload detected, created ArrayBuffer
        //     with "
        //     << size << " bytes" << std::endl;
      } else {
        // Regular string body
        request.body = std::string(cRequest->body, cRequest->body_len);
      }
    }

    // std::cout << "[HTTP Server] Received request: " << request.method << " "
    //           << request.path << ", ID: " << request.requestId << std::endl;

    // 保存 requestId 用于后续响应 (already copied above)

    // 调用 JavaScript 回调
    auto responsePromise = handler(request);

    // 使用 addOnResolvedListener 处理 Promise 结果
    responsePromise->addOnResolvedListener(
        [requestId](
            const std::variant<
                HttpResponse, std::shared_ptr<Promise<HttpResponse>>> &result) {
          // 处理返回值（可能是直接的响应或者 Promise）
          if (std::holds_alternative<HttpResponse>(result)) {
            HttpResponse response = std::get<HttpResponse>(result);
            extractAndSendResponse(requestId, response);
          } else {
            // 如果是 Promise，等待它完成
            auto promise =
                std::get<std::shared_ptr<Promise<HttpResponse>>>(result);
            promise->addOnResolvedListener(
                [requestId](const HttpResponse &resp) {
                  extractAndSendResponse(requestId, resp);
                });
            promise->addOnRejectedListener(
                [requestId](const std::exception_ptr &error) {
                  // 发送错误响应
                  HttpResponse errorResp;
                  errorResp.statusCode = 500;
                  errorResp.body = "Internal Server Error";
                  extractAndSendResponse(requestId, errorResp);
                });
          }
        });

    responsePromise->addOnRejectedListener(
        [requestId](const std::exception_ptr &error) {
          // 发送错误响应
          HttpResponse errorResp;
          errorResp.statusCode = 500;
          errorResp.body = "Internal Server Error";
          extractAndSendResponse(requestId, errorResp);
        });
    responseScheduled = true;

  } catch (const std::exception &e) {
    std::cerr << "Error in c_request_callback: " << e.what() << std::endl;
    if (!responseScheduled && !requestId.empty()) {
      HttpResponse errorResp;
      errorResp.statusCode = 500;
      errorResp.body = std::string("Internal Server Error: ") + e.what();
      extractAndSendResponse(requestId, errorResp);
    }
  } catch (...) {
    std::cerr << "Unknown error in c_request_callback" << std::endl;
    if (!responseScheduled && !requestId.empty()) {
      HttpResponse errorResp;
      errorResp.statusCode = 500;
      errorResp.body = "Internal Server Error";
      extractAndSendResponse(requestId, errorResp);
    }
  }

  // 释放 C 请求资源
  free_http_request(cRequest);
}

HybridHttpServer::HybridHttpServer() : HybridObject(TAG) {
  // Constructor
}

HybridHttpServer::~HybridHttpServer() {
  // g_serverContext 是进程级全局单例（由 stop()/stopAppServer() 清理 handler），
  // 不能在单个 HybridHttpServer 实例析构时 delete，否则旧实例被 GC 会破坏运行中的服务。
}

std::shared_ptr<Promise<double>> HybridHttpServer::start(
    double port,
    const std::function<std::shared_ptr<Promise<
        std::variant<HttpResponse, std::shared_ptr<Promise<HttpResponse>>>>>(
        const HttpRequest &)> &handler,
    const std::optional<std::string> &host,
    std::optional<double> workerThreads) {
  return Promise<double>::async([port, handler, host, workerThreads]() -> double {
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    // 创建或更新全局上下文
    {
      std::lock_guard<std::mutex> lock(g_contextMutex);
      if (!g_serverContext) {
        g_serverContext = new ServerContext();
      }
      g_serverContext->handler = handler;
    }

    // 注册前后台生命周期回调（首次调用时）
    register_lifecycle_callbacks_if_needed();

    // 启动服务器
    int portInt = static_cast<int>(port);
    const char *hostCStr = host.has_value() ? host.value().c_str() : nullptr;

    // worker 线程数：0 或省略 = 按 CPU 核数（tokio 默认）。
    // 非正数一律归 0 —— 负值若透传给 tokio 会 panic（实测过 builder 的断言）。
    int workerThreadsInt = 0;
    if (workerThreads.has_value() && workerThreads.value() > 0) {
      workerThreadsInt = static_cast<int>(workerThreads.value());
    }

    int actualPort =
        start_server_with_options(portInt, hostCStr, c_request_callback,
                                  workerThreadsInt);

    if (actualPort > 0) {
      g_serverRunning = true;
      g_serverPort = actualPort;
    }

    return static_cast<double>(actualPort);
  });
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::sendResponse(const std::string &requestId,
                               const HttpResponse &response) {

  // 复制其他需要的数据
  std::string bodyStr = response.body.has_value() ? response.body.value() : "";
  std::string headersJson = serializeHeaders(response.headers);
  int statusCode = static_cast<int>(response.statusCode);

  return Promise<bool>::async(
      [requestId, statusCode, headersJson, bodyStr]() -> bool {
        const char *body = "";
        size_t bodyLen = 0;

        // 优先使用 binaryBody（二进制数据）
        if (!bodyStr.empty()) {
          body = bodyStr.c_str();
          bodyLen = bodyStr.length();
        }

        // std::cout << "[HTTP Server] Sending response (sendResponse) for
        // request: "
        //           << requestId << ", status: " << statusCode
        //           << ", headers: " << headersJson << ", body length: " <<
        //           bodyLen
        //           << std::endl;

        return send_response(requestId.c_str(), statusCode, headersJson.c_str(),
                             body, static_cast<int>(bodyLen));
      });
}

std::shared_ptr<Promise<void>> HybridHttpServer::stop() {
  return Promise<void>::async([]() {
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    stop_server();

    g_serverRunning = false;
    g_serverPort = 0;

    // 清理回调
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (g_serverContext) {
      g_serverContext->handler = nullptr;
    }
  });
}

std::shared_ptr<Promise<ServerStats>> HybridHttpServer::getStats() {
  return Promise<ServerStats>::async([]() -> ServerStats {
    ServerStats stats;
    stats.totalRequests = 0;
    stats.activeConnections = 0;
    stats.bytesSent = 0;
    stats.bytesReceived = 0;
    stats.uptime = 0;
    stats.errorCount = 0;

    const char *statsJson = get_server_stats();
    if (statsJson == nullptr) {
      return stats;
    }

    // 解析 `"key":<数字>` 形式的字段。
    // 为什么手写而不引 JSON 库：这里只需要 6 个**数字**字段，且
    // `JsonEscape.hpp` 已有同类的手写解析先例；引入 nlohmann 会给整个 pod 加依赖。
    //
    // ⚠️ 内存所有权：get_server_stats 返回的是**堆分配**字符串（Rust 侧
    // CString::into_raw），必须 free_string —— 改之前它返回静态字面量、不能释放。
    std::string json(statsJson);
    free_string(const_cast<char *>(statsJson));

    auto readNumber = [&json](const char *key, double *out) {
      const std::string needle = std::string("\"") + key + "\":";
      size_t pos = json.find(needle);
      if (pos == std::string::npos) return;
      pos += needle.size();
      while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) pos++;
      size_t end = pos;
      while (end < json.size() &&
             ((json[end] >= '0' && json[end] <= '9') || json[end] == '.' ||
              json[end] == '-' || json[end] == '+' || json[end] == 'e' ||
              json[end] == 'E')) {
        end++;
      }
      if (end == pos) return;
      try {
        *out = std::stod(json.substr(pos, end - pos));
      } catch (...) {
        // 解析失败就保留默认值 0 —— 统计信息不该让 getStats() 整体失败
      }
    };

    readNumber("totalRequests", &stats.totalRequests);
    readNumber("activeConnections", &stats.activeConnections);
    readNumber("bytesSent", &stats.bytesSent);
    readNumber("bytesReceived", &stats.bytesReceived);
    readNumber("uptime", &stats.uptime);
    readNumber("errorCount", &stats.errorCount);

    return stats;
  });
}

std::shared_ptr<Promise<bool>> HybridHttpServer::isRunning() {
  return Promise<bool>::async([]() -> bool {
    // 快速路径：标记为 false，无需探测
    if (!g_serverRunning) return false;
    // TCP connect 探测 socket 是否真的在监听
    return probe_server_alive(g_serverPort);
  });
}

std::shared_ptr<Promise<double>>
HybridHttpServer::startStaticServer(double port, const std::string &rootDir,
                                    const std::optional<std::string> &host) {
  return Promise<double>::async([port, rootDir, host]() -> double {
    int portInt = static_cast<int>(port);
    const char *hostCStr = host.has_value() ? host.value().c_str() : nullptr;

    register_lifecycle_callbacks_if_needed();

    int actualPort = start_static_server(portInt, hostCStr, rootDir.c_str());

    if (actualPort > 0) {
      g_serverRunning = true;
      g_serverPort = actualPort;
    }

    return static_cast<double>(actualPort);
  });
}

std::shared_ptr<Promise<void>> HybridHttpServer::stopStaticServer() {
  return Promise<void>::async([]() {
    stop_static_server();
    g_serverRunning = false;
    g_serverPort = 0;
  });
}

std::shared_ptr<Promise<double>> HybridHttpServer::startAppServer(
    double port, const std::string &rootDir,
    const std::function<std::shared_ptr<Promise<
        std::variant<HttpResponse, std::shared_ptr<Promise<HttpResponse>>>>>(
        const HttpRequest &)> &handler,
    const std::optional<std::string> &host) {
  return Promise<double>::async([port, rootDir, handler, host]() -> double {
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    // Create or update global context
    {
      std::lock_guard<std::mutex> lock(g_contextMutex);
      if (!g_serverContext) {
        g_serverContext = new ServerContext();
      }
      g_serverContext->handler = handler;
    }

    register_lifecycle_callbacks_if_needed();

    // Start server
    int portInt = static_cast<int>(port);
    const char *hostCStr = host.has_value() ? host.value().c_str() : nullptr;
    // Using "start_app_server" from C library
    int actualPort = start_app_server(portInt, hostCStr, rootDir.c_str(),
                                      c_request_callback);

    if (actualPort > 0) {
      g_serverRunning = true;
      g_serverPort = actualPort;
    }

    return static_cast<double>(actualPort);
  });
}

std::shared_ptr<Promise<void>> HybridHttpServer::stopAppServer() {
  return Promise<void>::async([]() {
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    stop_app_server();
    g_serverRunning = false;
    g_serverPort = 0;

    // Clean up callback
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (g_serverContext) {
      g_serverContext->handler = nullptr;
    }
  });
}

std::shared_ptr<Promise<double>> HybridHttpServer::startServerWithConfig(
    double port,
    const std::function<std::shared_ptr<Promise<
        std::variant<HttpResponse, std::shared_ptr<Promise<HttpResponse>>>>>(
        const HttpRequest &)> &handler,
    const std::string &configJson, const std::optional<std::string> &host) {
  return Promise<double>::async([port, handler, configJson, host]() -> double {
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    // Create or update global context
    {
      std::lock_guard<std::mutex> lock(g_contextMutex);
      if (!g_serverContext) {
        g_serverContext = new ServerContext();
      }
      g_serverContext->handler = handler;
    }

    // Start server with config
    int portInt = static_cast<int>(port);
    const char *hostCStr = host.has_value() ? host.value().c_str() : nullptr;

    register_lifecycle_callbacks_if_needed();

    int actualPort = start_server_with_config(
        portInt, hostCStr, c_request_callback, configJson.c_str());

    if (actualPort > 0) {
      g_serverRunning = true;
      g_serverPort = actualPort;
    }

    return static_cast<double>(actualPort);
  });
}

void HybridHttpServer::sendHttpResponse(const std::string &requestId,
                                        const HttpResponse &response) {
  extractAndSendResponse(requestId, response);
}

std::shared_ptr<Promise<std::string>>
HybridHttpServer::readRequestBodyChunk(const std::string &requestId) {
  return Promise<std::string>::async([requestId]() -> std::string {
    // Buffer size 64KB
    const int BUFFER_SIZE = 64 * 1024;
    std::vector<char> buffer(BUFFER_SIZE);

    int bytesRead =
        read_request_body_chunk(requestId.c_str(), buffer.data(), BUFFER_SIZE);

    if (bytesRead < 0) {
      throw std::runtime_error("Failed to read request body chunk");
    } else if (bytesRead == 0) {
      return "";
    } else {
      return std::string(buffer.data(), bytesRead);
    }
  });
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::writeResponseChunk(const std::string &requestId,
                                     const std::string &chunk) {
  return Promise<bool>::async([requestId, chunk]() -> bool {
    return write_response_chunk(requestId.c_str(), chunk.c_str(),
                                static_cast<int>(chunk.length()));
  });
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::endResponse(const std::string &requestId, double statusCode,
                              const std::string &headersJson) {
  return Promise<bool>::async([requestId, statusCode, headersJson]() -> bool {
    int code = static_cast<int>(statusCode);
    return end_response(requestId.c_str(), code, headersJson.c_str());
  });
}

void HybridHttpServer::setCorsConfig(const std::string &corsJson) {
  set_cors_config(corsJson.c_str());
}

std::shared_ptr<Promise<bool>> HybridHttpServer::sendBinaryResponse(
    const std::string &requestId, double statusCode,
    const std::string &headersJson, const std::shared_ptr<ArrayBuffer> &body) {
  // 关键：在 JS 线程上同步复制 ArrayBuffer 数据
  // 这样可以确保在进入异步上下文之前数据已被安全复制
  std::vector<uint8_t> binaryData;
  if (body && body->data() && body->size() > 0) {
    const uint8_t *data = body->data();
    size_t size = body->size();
    binaryData.assign(data, data + size);
    // std::cout << "[HTTP Server] sendBinaryResponse: copied " << size
    //           << " bytes on JS thread" << std::endl;
  }

  int code = static_cast<int>(statusCode);

  // 使用移动语义将数据传入异步上下文
  return Promise<bool>::async([requestId, code, headersJson,
                               binaryData = std::move(binaryData)]() -> bool {
    const char *bodyPtr = "";
    size_t bodyLen = 0;

    if (!binaryData.empty()) {
      bodyPtr = reinterpret_cast<const char *>(binaryData.data());
      bodyLen = binaryData.size();
    }

    // std::cout
    //     << "[HTTP Server] sendBinaryResponse: sending response for request "
    //     << requestId << ", status: " << code << ", body length: " << bodyLen
    //     << std::endl;

    return send_response(requestId.c_str(), code, headersJson.c_str(), bodyPtr,
                         static_cast<int>(bodyLen));
  });
}

// ==================== 请求中断通知 ====================

// 全局「请求被客户端中断」处理器（原生 server 是单例，所以只有一个）
static std::function<void(const std::string &)> g_abortHandler;
static std::mutex g_abortHandlerMutex;

// C 回调：由 Rust 在**原生线程**上调用（见 rn_http_server.h 的说明）。
//
// 这里为什么**不需要**手动切回 JS 线程：`g_abortHandler` 的静态类型是
// `std::function<void(const std::string &)>`，Nitro 的 JSIConverter 对它生成的实现是
// `AsyncJSCallback`（判据是 `is_promise_v<R> || std::is_void_v<R>`，void 命中），
// 而 `AsyncJSCallback::operator()` 直接走 `Dispatcher::runAsync` —— 线程编组由 Nitro
// 负责。与既有的 `c_websocket_callback` 同形（那条链路已真机验证）。
// 反过来，若在这里再调一次 ThreadUtils 就会变成**双重投递**。
static void c_request_aborted_callback(const char *requestId) {
  if (!requestId) {
    return;
  }

  std::function<void(const std::string &)> handler;
  {
    std::lock_guard<std::mutex> lock(g_abortHandlerMutex);
    if (!g_abortHandler) {
      return;
    }
    handler = g_abortHandler;
  }

  try {
    // 立刻拷成 std::string：C 侧指针只在调用期间有效（见 rn_http_server.h）
    handler(std::string(requestId));
  } catch (const std::exception &e) {
    std::cerr << "Error in c_request_aborted_callback: " << e.what()
              << std::endl;
  }
}

void HybridHttpServer::setRequestAbortedHandler(
    const std::function<void(const std::string &)> &handler) {
  {
    std::lock_guard<std::mutex> lock(g_abortHandlerMutex);
    g_abortHandler = handler;
  }
  _abortHandler = handler;

  // 立即注册（与 setWebSocketHandler 一致，不等到 start）：原生侧 ABORT_CALLBACK
  // 是全局静态，跟某个 server 有没有启动无关。也刻意**不**在 stop() 里注销 ——
  // 停了就不会再有请求，注销反而会让「先 setHandler 再 start」的顺序变得脆弱。
  set_request_aborted_callback(c_request_aborted_callback);
}

// ==================== WebSocket API ====================

// 全局 WebSocket 事件处理器
static std::function<void(const WebSocketEvent &)> g_wsHandler;
static std::mutex g_wsHandlerMutex;

// C 回调函数：从 Rust 服务器调用
static void c_websocket_callback(const ::WebSocketEvent *cEvent) {
  if (!cEvent) {
    return;
  }

  std::function<void(const WebSocketEvent &)> handler;
  {
    std::lock_guard<std::mutex> lock(g_wsHandlerMutex);
    if (!g_wsHandler) {
      return;
    }
    handler = g_wsHandler;
  }

  try {
    WebSocketEvent event;

    if (cEvent->connection_id) {
      event.connectionId = std::string(cEvent->connection_id);
    }

    // 转换事件类型
    switch (cEvent->event_type) {
    case 1:
      event.type = WebSocketEventType::OPEN;
      break;
    case 2:
      event.type = WebSocketEventType::MESSAGE;
      break;
    case 3:
      event.type = WebSocketEventType::CLOSE;
      break;
    case 4:
      event.type = WebSocketEventType::ERROR;
      break;
    default:
      return;
    }

    // 路径
    if (cEvent->path) {
      event.path = std::string(cEvent->path);
    }

    // 查询字符串
    if (cEvent->query) {
      event.query = std::string(cEvent->query);
    }

    // HTTP 头 JSON
    if (cEvent->headers_json) {
      event.headersJson = std::string(cEvent->headers_json);
    }

    // 文本数据
    if (cEvent->text_data && cEvent->text_len >= 0) {
      event.textData = std::string(cEvent->text_data, cEvent->text_len);
    }

    // 二进制数据
    if (cEvent->binary_data && cEvent->binary_len >= 0) {
      size_t size = static_cast<size_t>(cEvent->binary_len);
      auto buffer = ArrayBuffer::copy(
          reinterpret_cast<const uint8_t *>(cEvent->binary_data), size);
      event.binaryData = buffer;
    }

    // 关闭代码和原因
    if (cEvent->close_code > 0) {
      event.closeCode = static_cast<double>(cEvent->close_code);
    }
    if (cEvent->close_reason) {
      event.closeReason = std::string(cEvent->close_reason);
    }

    // 错误信息（仅 Error 事件）。不填的话 TS 侧只能拿到 "Unknown error"。
    if (cEvent->error_message) {
      event.errorMessage = std::string(cEvent->error_message);
    }

    // 调用 JavaScript 处理器
    handler(event);

  } catch (const std::exception &e) {
    std::cerr << "Error in c_websocket_callback: " << e.what() << std::endl;
  }
}

void HybridHttpServer::setWebSocketHandler(
    const std::function<void(const WebSocketEvent &)> &handler) {
  // 保存处理器
  {
    std::lock_guard<std::mutex> lock(g_wsHandlerMutex);
    g_wsHandler = handler;
  }
  _wsHandler = handler;

  // 设置 C 回调
  set_websocket_callback(c_websocket_callback);
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::wsSendText(const std::string &connectionId,
                             const std::string &message) {
  return Promise<bool>::async([connectionId, message]() -> bool {
    return ws_send_text(connectionId.c_str(), message.c_str());
  });
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::wsSendBinary(const std::string &connectionId,
                               const std::shared_ptr<ArrayBuffer> &data) {
  // 在 JS 线程上同步复制数据
  std::vector<uint8_t> binaryData;
  if (data && data->data() && data->size() > 0) {
    const uint8_t *dataPtr = data->data();
    size_t size = data->size();
    binaryData.assign(dataPtr, dataPtr + size);
  }

  return Promise<bool>::async(
      [connectionId, binaryData = std::move(binaryData)]() -> bool {
        const char *ptr =
            binaryData.empty()
                ? ""
                : reinterpret_cast<const char *>(binaryData.data());
        return ws_send_binary(connectionId.c_str(), ptr,
                              static_cast<int>(binaryData.size()));
      });
}

std::shared_ptr<Promise<bool>>
HybridHttpServer::wsClose(const std::string &connectionId,
                          std::optional<double> code,
                          const std::optional<std::string> &reason) {
  int closeCode = code.has_value() ? static_cast<int>(code.value()) : 1000;
  std::string closeReason = reason.has_value() ? reason.value() : "";

  return Promise<bool>::async([connectionId, closeCode, closeReason]() -> bool {
    return ws_close(connectionId.c_str(), closeCode, closeReason.c_str());
  });
}

} // namespace margelo::nitro::http_server
