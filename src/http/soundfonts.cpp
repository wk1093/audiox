#include "http/soundfonts.hpp"
#include "audio/effects/soundfont.hpp"
#include "json.hpp"
#include "scripting/keyboard.hpp"
#include <cstring>

int handleSoundFontRequest(HttpServer *server, int cfd, const char *method,
                          const char *path, const char *query, int upload) {
    using namespace audiox::effects;
    auto reply = [&](const char *status, const std::string &text) {
        return server->sendResponse(cfd, status, "application/json; charset=utf-8", text.data(), text.size());
    };
    auto failure = [&](const char *status, const std::string &error) {
        return reply(status, "{\"error\":\"" + audiox::json::escape(error.c_str()) + "\"}\n");
    };
    std::string error;
    if (!strcmp(path, "/api/soundfonts")) {
        if (strcmp(method, "GET")) return failure("405 Method Not Allowed", "Use GET");
        std::vector<std::string> fonts;
        if (!listSoundFonts(fonts, error)) return failure("500 Internal Server Error", error);
        std::string text = "{\"soundfonts\":[";
        for (size_t i = 0; i < fonts.size(); ++i)
            text += (i ? ",\"" : "\"") + audiox::json::escape(fonts[i].c_str()) + "\"";
        return reply("200 OK", text + "]}\n");
    }
    const bool uploading = !strcmp(path, "/api/soundfonts/upload");
    if (!uploading && strcmp(path, "/api/soundfonts/presets"))
        return failure("404 Not Found", "Unknown SoundFont endpoint");
    if (strcmp(method, uploading ? "PUT" : "GET"))
        return failure("405 Method Not Allowed", uploading ? "Use PUT" : "Use GET");
    char name[kSoundFontNameMax]{};
    if (!query || strncmp(query, "name_hex=", 9) ||
        !scriptHexDecode(query + 9, name, sizeof(name)) || !validSoundFontName(name))
        return failure("400 Bad Request", "Invalid SoundFont filename");
    if (uploading) {
        if (upload < 0) return failure("400 Bad Request", "Missing SoundFont upload");
        if (!installSoundFont(upload, name, error)) return failure("422 Unprocessable Entity", error);
        return reply("201 Created", "{\"ok\":true}\n");
    }
    std::vector<SoundFontPreset> presets;
    if (!soundFontPresets(name, presets, error)) return failure("422 Unprocessable Entity", error);
    std::string text = "{\"presets\":[";
    for (const auto &preset : presets) {
        if (preset.index) text += ",";
        text += "{\"index\":" + std::to_string(preset.index) +
            ",\"bank\":" + std::to_string(preset.bank) +
            ",\"program\":" + std::to_string(preset.program) +
            ",\"name\":\"" + audiox::json::escape(preset.name.c_str()) + "\"}";
    }
    return reply("200 OK", text + "]}\n");
}
