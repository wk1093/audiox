#pragma once

#include "defs.hpp"
#include "desktop/media.hpp"
#include "../context.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <stddef.h>
#include <stdint.h>

constexpr size_t HTTP_WEBSOCKET_CLIENTS = 4;
constexpr size_t HTTP_WEBSOCKET_FRAME_MAX = 49152;

struct HttpWebSocketClient {
    int fd{-1};
    uint32_t topics{};
    uint64_t lastActivityMs{};
    uint64_t connectedAtMs{};
    uint64_t blockedAtMs{};
    uint64_t pingAtMs{};
    uint64_t topicAtMs[5]{};
    uint8_t input[4096]{};
    size_t inputSize{};
    uint8_t output[HTTP_WEBSOCKET_FRAME_MAX + 128]{};
    size_t outputSize{};
    size_t outputOffset{};
    bool closeAfterFlush{};
    bool desktopIdentified{};
};

struct HttpServer;
struct HttpTransport;

enum class DesktopRouteState { Unknown, Pending, Succeeded, Failed, Disconnected, TimedOut };
enum class DesktopInventoryState { Unknown, Pending, Succeeded, Failed, Disconnected, TimedOut };
enum class DesktopRulesState { Unavailable, Pending, Succeeded, Failed };
enum class DesktopDefaultAvailability { Available, Disconnected, Unsupported, Waiting, Unavailable, StaleSession };
struct DesktopDefaultEvent {
    uint64_t serial{};
    uint32_t session{};
    char name[128]{};
    bool initial{};
};

bool buildHttpEventJson(HttpServer *server, const char *topic,
                        char *out, size_t capacity, size_t *length);

const char *audioxDetectBoard();
// Moves a legacy config.txt fan curve into fan settings and keeps the full-speed failsafe in config.txt.
void syncBootConfigFan(audiox::fan::Controller *fan);

int handleApiRequest(HttpServer *server,
                     int cfd,
                     const char *method,
                     const char *path,
                     const char *body,
                     size_t body_len,
                     const char *query = nullptr);

struct HttpServer {
    Audiox *app;

    int listen_fd;
    int started;
    char html_path[512];
    char body[16384];
    size_t body_len;
    char requestHost[256]{};
    bool apiRequest{};
    // Pi 5 MIDI diagnostics: slowest request handled on the main loop after startup.
    uint64_t slowestRequestMs{};
    char slowestRequest[64]{};
    std::unique_ptr<HttpTransport> transport;
    // Transport-owned after start; kept here for the protocol helpers.
    HttpWebSocketClient websocketClients[HTTP_WEBSOCKET_CLIENTS]{};
    HttpWebSocketClient desktopClient{};
    std::atomic<DesktopMedia> desktopMedia{DesktopMedia::Unavailable};

    HttpServer(Audiox *context);
    ~HttpServer();

    int startSocket() WARN_UNUSED;

    void poll();
    void recordSlowRequest(const std::string &header, uint64_t elapsedMs);
    void rebootAfterResponse(int command);
    bool canRespond(int cfd) const;
    int requestDesktopRoute(uint32_t stream, uint32_t sink, uint32_t *id = nullptr,
                            uint32_t session = 0);
    DesktopRouteState desktopRouteState(uint32_t id) const;
    int requestDesktopUpdate(const char *tag, uint32_t *id);
    DesktopRouteState desktopUpdateState(uint32_t id) const;
    int requestDesktopDefault(const char *name, uint32_t *id = nullptr, uint32_t session = 0,
                              bool userRequested = false);
    DesktopRouteState desktopDefaultState(uint32_t id) const;
    bool desktopDefault(char (&name)[128], uint32_t session = 0,
                        uint32_t *currentSession = nullptr, bool *pending = nullptr,
                        DesktopDefaultAvailability *availability = nullptr) const;
    bool peekDesktopDefaultEvent(DesktopDefaultEvent &event) const;
    void acknowledgeDesktopDefaultEvent(uint64_t serial);
    int requestDesktopInventory(uint32_t session, uint32_t *id);
    DesktopInventoryState desktopInventory(uint32_t id, std::string &nodes) const;
    DesktopRulesState desktopRules(std::string &text, int *routeStatus = nullptr) const;
    int updateDesktopRules(uint32_t session, const std::string &text);

    int sendResponse(int cfd,
                     const char *status,
                     const char *content_type,
                     const void *body,
                     size_t body_len,
                     const char *download_name = nullptr) const;
    int sendResponseWithHeaders(int cfd, const char *status, const char *content_type,
                                const void *body, size_t body_len,
                                const char *download_name, const char *headers,
                                bool allowSameOriginFrame = false) const;

    int sendFilePath(int cfd,
                     const char *path,
                     const char *content_type_override) const;

    int sendStaticFromWebRoot(int cfd, const char *path) const;
};