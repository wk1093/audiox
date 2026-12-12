#include "config/context.hpp"
#include "config/file.hpp"
#include "audio/context.hpp"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <algorithm>
#include <string>
#include <fcntl.h>
#include <unistd.h>

namespace {

static constexpr size_t ROUTE_TEXT_MAX = 256;
static constexpr size_t ROUTE_COUNT_MAX = AUDIO_GRAPH_MAX_EDGES;
static constexpr const char *ROUTING_SCHEMA_HEADER = "# audiox routing v";

static void trimRouteText(char *text);

static std::vector<std::string> loadRoutingHelpers() {
    std::vector<std::string> helpers;
    FILE *fp = fopen(ROUTING_REAL_FILE_PATH, "r");
    if (!fp) {
        return helpers;
    }
    ConfigTextSchemaStatus schema =
        checkConfigTextSchema(fp, ROUTING_SCHEMA_HEADER, ROUTING_SCHEMA_VERSION);
    if (schema == ConfigTextSchemaStatus::Unsupported ||
        schema == ConfigTextSchemaStatus::Invalid ||
        schema == ConfigTextSchemaStatus::IoError) {
        fclose(fp);
        return helpers;
    }

    char line[ROUTE_TEXT_MAX];
    while (fgets(line, sizeof(line), fp)) {
        trimRouteText(line);
        const char *id = strncmp(line, "node=", 5) == 0 ? line + 5 :
                         strncmp(line, "helper=", 7) == 0 ? line + 7 : "";
        if (isRoutingHelperId(id) &&
            std::find(helpers.begin(), helpers.end(), id) == helpers.end() &&
            helpers.size() < 32) {
            helpers.emplace_back(id);
        }
    }
    fclose(fp);
    return helpers;
}

static void trimRouteText(char *text) {
    if (!text) {
        return;
    }
    while (*text == ' ' || *text == '\t') {
        memmove(text, text + 1, strlen(text));
    }
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t' || text[len - 1] == '\n' || text[len - 1] == '\r')) {
        text[len - 1] = '\0';
        --len;
    }
}

static int loadRoutes(std::vector<std::string> *routes) {
    if (!routes) {
        return RET_ERR;
    }

    routes->clear();
    FILE *fp = fopen(ROUTING_REAL_FILE_PATH, "r");
    if (!fp) {
        if (errno == ENOENT) {
            return RET_OK;
        }
        printf("[CONFIG] [WARN] failed to open %s for reading: %s\n", ROUTING_REAL_FILE_PATH, strerror(errno));
        return RET_ERR;
    }
    ConfigTextSchemaStatus schema =
        checkConfigTextSchema(fp, ROUTING_SCHEMA_HEADER, ROUTING_SCHEMA_VERSION);
    if (schema == ConfigTextSchemaStatus::Unsupported ||
        schema == ConfigTextSchemaStatus::Invalid ||
        schema == ConfigTextSchemaStatus::IoError) {
        printf("[CONFIG] [WARN] unsupported or invalid routing schema in %s\n",
               ROUTING_REAL_FILE_PATH);
        fclose(fp);
        return RET_ERR;
    }

    char line[ROUTE_TEXT_MAX];
    while (fgets(line, sizeof(line), fp)) {
        trimRouteText(line);
        if (!line[0] || line[0] == '#') {
            continue;
        }
        if (strncmp(line, "edge=", 5) != 0) {
            continue;
        }
        if (routes->size() >= ROUTE_COUNT_MAX) {
            break;
        }
        routes->emplace_back(line + 5);
    }

    if (ferror(fp)) {
        printf("[CONFIG] [WARN] failed while reading %s: %s\n", ROUTING_REAL_FILE_PATH, strerror(errno));
        fclose(fp);
        return RET_ERR;
    }

    fclose(fp);
    return RET_OK;
}

static int saveRoutes(const std::vector<std::string> &routes) {
    ConfigTextSchemaStatus schema =
        checkConfigTextFileSchema(ROUTING_REAL_FILE_PATH, ROUTING_SCHEMA_HEADER,
                                  ROUTING_SCHEMA_VERSION);
    if (schema == ConfigTextSchemaStatus::Unsupported ||
        schema == ConfigTextSchemaStatus::Invalid ||
        schema == ConfigTextSchemaStatus::IoError) {
        printf("[CONFIG] [WARN] refusing to overwrite unsupported routing schema in %s\n",
               ROUTING_REAL_FILE_PATH);
        return RET_ERR;
    }
    const auto helpers = loadRoutingHelpers();
    audiox::AtomicConfigFile output(ROUTING_REAL_FILE_PATH);
    FILE *fp = output.get();
    if (!fp) {
        printf("[CONFIG] [WARN] failed to open %s for writing: %s\n", ROUTING_REAL_FILE_PATH, strerror(errno));
        return RET_ERR;
    }

    fprintf(fp, "# audiox routing v%u\n", ROUTING_SCHEMA_VERSION);
    for (const auto &id : helpers) fprintf(fp, "node=%s\n", id.c_str());
    for (size_t i = 0; i < routes.size() && i < ROUTE_COUNT_MAX; ++i) {
        fprintf(fp, "edge=%s\n", routes[i].c_str());
    }
    fprintf(fp, "\n");

    if (output.commit() != 0) {
        printf("[CONFIG] [WARN] failed to finalize %s: %s\n", ROUTING_REAL_FILE_PATH, strerror(errno));
        return RET_ERR;
    }
    return RET_OK;
}

static int saveRoutingHelper(bool enabled) {
    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) {
        return RET_ERR;
    }

    audiox::AtomicConfigFile output(ROUTING_REAL_FILE_PATH);
    FILE *fp = output.get();
    if (!fp) {
        printf("[CONFIG] [WARN] cannot stage routing helper settings: %s\n", strerror(errno));
        return RET_ERR;
    }
    fprintf(fp, "# audiox routing v%u\n", ROUTING_SCHEMA_VERSION);
    if (enabled) {
        fprintf(fp, "node=routing_helper\n");
    }
    for (size_t i = 0; i < routes.size() && i < ROUTE_COUNT_MAX; ++i) {
        fprintf(fp, "edge=%s\n", routes[i].c_str());
    }
    fprintf(fp, "\n");
    if (output.commit() == 0) return RET_OK;
    printf("[CONFIG] [WARN] cannot save routing helper settings: %s\n", strerror(errno));
    return RET_ERR;
}

} // namespace

RouterConfig::RouterConfig() {}

int RouterConfig::getRouteCount() const {
    std::vector<std::string> routes;
    int rc = loadRoutes(&routes);
    if (rc != RET_OK) {
        return -1;
    }
    return (int)routes.size();
}

void RouterConfig::getRoute(int index, char *out, size_t out_sz) const {
    if (!out || out_sz == 0) {
        return;
    }
    out[0] = '\0';

    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) {
        return;
    }
    if (index < 0 || (size_t)index >= routes.size()) {
        return;
    }

    size_t n = strnlen(routes[(size_t)index].c_str(), out_sz - 1);
    memcpy(out, routes[(size_t)index].c_str(), n);
    out[n] = '\0';
}

void RouterConfig::setRoute(int index, const char *route) {
    if (!route) {
        return;
    }

    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) {
        return;
    }
    if (index < 0 || (size_t)index >= routes.size()) {
        return;
    }

    routes[(size_t)index] = route;
    (void)saveRoutes(routes);
}

void RouterConfig::addRoute(const char *route) {
    if (!route || !route[0]) {
        return;
    }

    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) {
        return;
    }
    if (routes.size() >= ROUTE_COUNT_MAX) {
        return;
    }

    routes.emplace_back(route);
    (void)saveRoutes(routes);
}

void RouterConfig::removeRoute(int index) {
    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) {
        return;
    }
    if (index < 0 || (size_t)index >= routes.size()) {
        return;
    }

    routes.erase(routes.begin() + index);
    (void)saveRoutes(routes);
}

void RouterConfig::replaceAllRoutes(const char *const *routes, size_t count) {
    if (!routes) {
        return;
    }
    std::vector<std::string> rv;
    rv.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (routes[i] && routes[i][0]) {
            rv.emplace_back(routes[i]);
        }
    }
    (void)saveRoutes(rv);
}

bool RouterConfig::hasRoutingHelper() const {
    return !loadRoutingHelpers().empty();
}

void RouterConfig::setRoutingHelper(bool enabled) {
    (void)saveRoutingHelper(enabled);
}

std::vector<std::string> RouterConfig::routingHelpers() const {
    return loadRoutingHelpers();
}

int RouterConfig::updateRoutingHelper(bool create, std::string &id) {
    auto helpers = loadRoutingHelpers();
    std::vector<std::string> routes;
    if (loadRoutes(&routes) != RET_OK) return RET_ERR;
    if (create) {
        if (helpers.size() >= 32) return RET_ERR;
        unsigned number = 1;
        do { id = "routing_helper_" + std::to_string(number++); }
        while (std::find(helpers.begin(), helpers.end(), id) != helpers.end());
        helpers.push_back(id);
    } else {
        auto found = std::find(helpers.begin(), helpers.end(), id);
        if (found == helpers.end()) return RET_ERR;
        helpers.erase(found);
        routes.erase(std::remove_if(routes.begin(), routes.end(), [&](const std::string &route) {
            const auto first = route.find(',');
            const auto second = route.find(',', first == std::string::npos ? first : first + 1);
            return route.substr(0, first) == id ||
                (first != std::string::npos && route.substr(first + 1, second - first - 1) == id);
        }), routes.end());
    }
    return replaceSceneRoutes(routes, helpers);
}

int RouterConfig::replaceSceneRoutes(const std::vector<std::string> &routes, bool helper) {
    return replaceSceneRoutes(routes, helper ? std::vector<std::string>{"routing_helper"} :
                                               std::vector<std::string>{});
}

int RouterConfig::replaceSceneRoutes(const std::vector<std::string> &routes,
                                    const std::vector<std::string> &helpers) {
    if (routes.size() > ROUTE_COUNT_MAX) return RET_ERR;
    if (helpers.size() > 32) return RET_ERR;
    for (const auto &id : helpers) if (!isRoutingHelperId(id.c_str())) return RET_ERR;
    const auto schema = checkConfigTextFileSchema(ROUTING_REAL_FILE_PATH,
        ROUTING_SCHEMA_HEADER, ROUTING_SCHEMA_VERSION);
    if (schema == ConfigTextSchemaStatus::Unsupported || schema == ConfigTextSchemaStatus::Invalid ||
        schema == ConfigTextSchemaStatus::IoError) return RET_ERR;
    audiox::AtomicConfigFile output(ROUTING_REAL_FILE_PATH);
    FILE *fp = output.get();
    if (!fp) {
        printf("[CONFIG] [WARN] cannot stage scene routing: %s\n", strerror(errno));
        return RET_ERR;
    }
    fprintf(fp, "# audiox routing v%u\n", ROUTING_SCHEMA_VERSION);
    for (const auto &id : helpers) fprintf(fp, "node=%s\n", id.c_str());
    for (const auto &route : routes) fprintf(fp, "edge=%s\n", route.c_str());
    if (output.commit() == 0) return RET_OK;
    printf("[CONFIG] [WARN] cannot save scene routing: %s\n", strerror(errno));
    return RET_ERR;
}
