#include "audio/plugin_package.hpp"
#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace audiox::plugin;

namespace {
std::vector<uint8_t> module() {
    // Archive validation checks framing; LLVM validation belongs to the compiler.
    return {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0};
}
Entry textEntry(uint32_t kind, const char *name, const std::string &text) {
    return Entry{kind, name, std::vector<uint8_t>(text.begin(), text.end())};
}
std::vector<Entry> entries(const std::string &id = "plugin_gain") {
    return {textEntry(Metadata, "axm.txt", "id=" + id +
            "\nname=Gain\nversion=1.0\napi=1\nparam=gain|Gain|0|2|1\n"),
            Entry{Module, "module.bc", module()}, textEntry(Asset, "index.html", "<p>Gain</p>"),
            textEntry(Asset, "controls.js", "window.gain=1;"),
            textEntry(Asset, "style.css", "body{color:white}")};
}
std::vector<uint8_t> encode(const std::vector<Entry> &source) {
    std::vector<uint8_t> bytes; std::string error;
    assert(buildPackage(source, bytes, error) && error.empty());
    return bytes;
}
void write(const std::string &path, const std::string &text) {
    std::ofstream stream(path, std::ios::binary); stream << text;
    assert(stream.good());
}
}

int main() {
    Package package;
    PackageMetadata metadata;
    std::string error;
    const std::string header = "id=plugin_controls\nname=Controls\nversion=1\napi=1\n";
    const std::string controls = header +
        "param=drive|Custom drive|0|2|1\ncontrol=drive|float|x|0.01|Custom saturation help.|\n"
        "param=count|Count|1|10|3\ncontrol=count|integer||1|Number of stages.|\n"
        "param=active|Active|0|1|1\ncontrol=active|boolean||1|Enable processing.|\n"
        "param=mode|Mode|0|2|1\ncontrol=mode|enum||1|Select mode.|Clean~Warm~Hot\n"
        "text=note|Note|My preset|UI-only note.\n";
    assert(parseMetadata(controls, metadata, error));
    assert(metadata.paramCount == 4 && metadata.textCount == 1);
    assert(!strcmp(metadata.params[0].description, "Custom saturation help."));
    assert(!strcmp(metadata.params[1].type, "integer"));
    assert(!strcmp(metadata.params[3].options, "Clean~Warm~Hot"));
    assert(!strcmp(metadata.texts[0].defaultValue, "My preset"));
    for (const auto& suffix : {
        "control=absent|float||0.1|Help|\n",
        "param=x|X|0|1|0\ncontrol=x|string||1||\n",
        "param=x|X|0|2|0\ncontrol=x|boolean||1||\n",
        "param=x|X|0|2|0\ncontrol=x|enum||1||A~B\n",
        "param=x|X|0|2|0.5\ncontrol=x|integer||1||\n",
        "param=x|X|0|2|0\ncontrol=x|float||0||\n",
        "param=x|X|0|1|0\ntext=x|X||\n"})
        assert(!parseMetadata(header + suffix, metadata, error));
    std::string many = header;
    for (unsigned i = 0; i < 32; ++i) many += "param=p" + std::to_string(i) + "|P|0|1|0\n";
    assert(parseMetadata(many, metadata, error) && metadata.paramCount == 32);
    assert(!parseMetadata(many + "param=extra|Extra|0|1|0\n", metadata, error));
    assert(!parseMetadata(many + "text=extra|Extra||\n", metadata, error));
    std::string textOnly = header;
    for (unsigned i = 0; i < 32; ++i) textOnly += "text=t" + std::to_string(i) + "|Text||\n";
    assert(parseMetadata(textOnly, metadata, error) && metadata.paramCount == 0 && metadata.textCount == 32);
    assert(!parseMetadata(textOnly + "text=extra|Text||\n", metadata, error));
    auto source = entries();
    auto bytes = encode(source);
    assert(parsePackage(bytes.data(), bytes.size(), package, error, true));
    assert(std::string(package.metadata.id) == "plugin_gain" && package.metadata.paramCount == 1);
    assert(package.metadata.params[0].defaultValue == 1);
    for (const char *id : {"", "gain", "plugin_", "plugin_1", "plugin_A", "plugin_a-b",
                           "plugin_abcdefghijklmnopq", "plugin_../x"})
        assert(!validId(id));
    assert(validId("plugin_abcdefghijklmnop"));
    for (const char *name : {"", "../x.js", "a..js", ".js", "a/b.js", "a\\b.js",
                             "module.so", "axm.txt", "a.png", "a.JS", "a b.js", "A.js"})
        assert(!validAssetName(name));
    assert(validAssetName("index.html") && validAssetName("controls_2.js"));
    for (const std::string &text : std::vector<std::string>{
            std::string("id=plugin_gain\nname=X\nversion=1\n"),
            "id=plugin_gain\nname=X\nversion=1\napi=2\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\napi=1\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nunknown=x\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\n\n",
            "id=plugin_gain\r\nname=X\nversion=1\napi=1\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nparam=x|X|nan|1|0\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nparam=x|X|1|1|1\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nparam=x|X|0|1|2\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nparam=x|X|0|1|0\nparam=x|X|0|1|0\n",
            "id=plugin_gain\nname=X\nversion=1\napi=1\nparam=x|X|0|1|0|x\n"})
        assert(!parseMetadata(text, metadata, error));
    for (size_t length = 0; length < bytes.size(); ++length)
        assert(!parsePackage(bytes.data(), length, package, error));
    assert(!parsePackage(nullptr, bytes.size(), package, error));
    for (auto mutation : std::vector<std::pair<size_t, uint8_t>>{
            {0, 'X'}, {8, 3}, {12, 0}, {12, 19}, {16, 99}, {20, 255},
            {24, 255}, {32, static_cast<uint8_t>(bytes[32] ^ 1)}}) {
        auto corrupt = bytes; corrupt[mutation.first] = mutation.second;
        assert(!parsePackage(corrupt.data(), corrupt.size(), package, error));
    }
    auto corrupt = bytes; corrupt.push_back(0);
    assert(!parsePackage(corrupt.data(), corrupt.size(), package, error));
    std::vector<uint8_t> out;
    auto invalid = source; invalid.push_back(source[2]);
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[2].name = "../bad.js";
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[0].name = "other.txt";
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid.erase(invalid.begin() + 1);
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[2].data.resize(kMaxAssetBytes + 1);
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[0].data.resize(kMaxMetadataBytes + 1);
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[1].data.resize(kMaxModuleBytes + 1);
    assert(!buildPackage(invalid, out, error));
    invalid = source;
    for (unsigned i = 0; i < 16; ++i)
        invalid.push_back(textEntry(Asset, ("extra" + std::to_string(i) + ".js").c_str(), ""));
    assert(!buildPackage(invalid, out, error));
    invalid = source; invalid[0].data = std::vector<uint8_t>{'a', 0, 'b'};
    assert(!buildPackage(invalid, out, error));
    for (size_t at : {size_t(0), size_t(1), size_t(2), size_t(3)}) {
        invalid = source; invalid[1].data[at] = 255;
        assert(!buildPackage(invalid, out, error));
    }
    invalid = source; invalid[1].name = "module.so";
    assert(!buildPackage(invalid, out, error));
    assert(error.find("rebuild required") != std::string::npos);
    invalid = source; invalid[1].data = {0x7f, 'E', 'L', 'F'};
    assert(!buildPackage(invalid, out, error));
    assert(error.find("rebuild required") != std::string::npos);
    auto legacy = bytes;
    legacy[8] = 1;
    assert(!parsePackage(legacy.data(), legacy.size(), package, error));
    assert(error.find("rebuild required") != std::string::npos);

    const std::string base = "tests/.plugin-package-" + std::to_string(getpid());
    const std::string root = base + "/plugins";
    assert(!std::filesystem::exists(base));
    std::vector<PackageMetadata> installed;
    std::string asset;
    assert(listPackages(root, installed, error) && installed.empty());
    assert(!std::filesystem::exists(base));
    assert(!listPackages(base + "/../bad", installed, error));
    assert(!listPackages(std::string("tests/bad\0hidden", 16), installed, error));
    assert(!installPackage(legacy.data(), legacy.size(), root, error));
    assert(!std::filesystem::exists(base));
    const mode_t previousMask = umask(0077);
    assert(installPackage(bytes.data(), bytes.size(), root, error));
    umask(previousMask);
    struct stat installedMode{};
    assert(stat((root + "/plugin_gain/module.bc").c_str(), &installedMode) == 0);
    assert((installedMode.st_mode & 0777) == 0644);
    assert(stat(root.c_str(), &installedMode) == 0 && (installedMode.st_mode & 0777) == 0755);
    assert(stat((root + "/plugin_gain").c_str(), &installedMode) == 0 &&
           (installedMode.st_mode & 0777) == 0755);
    assert(!installPackage(bytes.data(), bytes.size(), root, error));
    assert(listPackages(root, installed, error) && installed.size() == 1);
    assert(readPluginAsset("plugin_gain", "index.html", root, asset, error) && asset == "<p>Gain</p>");
    assert(!readPluginAsset("plugin_gain", "module.bc", root, asset, error));
    assert(!readPluginAsset("../bad", "index.html", root, asset, error));
    assert(!readPluginAsset("plugin_gain", "../axm.txt", root, asset, error));
    const std::string plugin = root + "/plugin_gain";
    const auto legacyInstalled = [&](const std::string &id) {
        const auto archive = encode(entries(id));
        assert(installPackage(archive.data(), archive.size(), root, error));
        const std::string path = root + "/" + id;
        std::ifstream input(path + "/.checksums", std::ios::binary);
        std::string oldManifest{std::istreambuf_iterator<char>(input), {}};
        assert(oldManifest.size() >= 16);
        oldManifest[8] = 1;
        const auto moduleName = oldManifest.find("module.bc");
        assert(moduleName != std::string::npos);
        oldManifest.replace(moduleName, 9, "module.so");
        write(path + "/.checksums", oldManifest);
        assert(rename((path + "/module.bc").c_str(), (path + "/module.so").c_str()) == 0);
        write(path + "/module.so", "\177ELF legacy");
        return path;
    };
    const auto oldPlugin = legacyInstalled("plugin_legacy");
    assert(listPackages(root, installed, error) && error.empty() && installed.size() == 1);
    assert(!std::filesystem::exists(oldPlugin) && std::filesystem::exists(plugin));
    assert(listPackages(root, installed, error) && installed.size() == 1);
    assert(readPluginAsset("plugin_gain", "index.html", root, asset, error));

    // Installation also scans the catalog, so old modules cannot block replacements.
    legacyInstalled("plugin_legacy");
    auto replacement = encode(entries("plugin_legacy"));
    assert(installPackage(replacement.data(), replacement.size(), root, error));
    assert(std::filesystem::exists(oldPlugin + "/module.bc"));
    assert(removePackage("plugin_legacy", root, error));

    legacyInstalled("plugin_legacy");
    assert(unlink((oldPlugin + "/module.so").c_str()) == 0);
    assert(symlink("../../secret.html", (oldPlugin + "/module.so").c_str()) == 0);
    assert(!listPackages(root, installed, error));
    assert(error.find("cannot remove legacy plugin plugin_legacy") != std::string::npos);
    assert(std::filesystem::exists(oldPlugin + "/axm.txt"));
    assert(unlink((oldPlugin + "/module.so").c_str()) == 0);
    write(oldPlugin + "/unknown.txt", "keep");
    assert(!listPackages(root, installed, error));
    assert(std::filesystem::exists(oldPlugin + "/axm.txt"));
    assert(unlink((oldPlugin + "/unknown.txt").c_str()) == 0);
    // A partially removed old package is still recognized by its format marker.
    assert(listPackages(root, installed, error) && installed.size() == 1);
    assert(!std::filesystem::exists(oldPlugin));
    write(plugin + "/controls.js", "corrupt");
    assert(!listPackages(root, installed, error));
    assert(!readPluginAsset("plugin_gain", "index.html", root, asset, error));
    write(plugin + "/controls.js", "window.gain=1;");
    assert(listPackages(root, installed, error));
    assert(link((plugin + "/controls.js").c_str(), (base + "/linked.js").c_str()) == 0);
    assert(!listPackages(root, installed, error));
    assert(!readPluginAsset("plugin_gain", "controls.js", root, asset, error));
    assert(unlink((base + "/linked.js").c_str()) == 0);
    assert(listPackages(root, installed, error));
    write(plugin + "/unexpected.js", "");
    assert(!listPackages(root, installed, error));
    assert(unlink((plugin + "/unexpected.js").c_str()) == 0);
    const std::string manifest = plugin + "/.checksums";
    std::ifstream manifestInput(manifest, std::ios::binary);
    const std::string originalManifest((std::istreambuf_iterator<char>(manifestInput)), {});
    assert(!originalManifest.empty());
    write(manifest, originalManifest + "extra");
    assert(!listPackages(root, installed, error));
    assert(std::filesystem::exists(plugin + "/module.bc"));
    write(manifest, originalManifest);
    assert(listPackages(root, installed, error));
    write(plugin + "/module.bc", "not bitcode");
    assert(!listPackages(root, installed, error));
    assert(removePackage("plugin_gain", root, error));
    assert(installPackage(bytes.data(), bytes.size(), root, error));
    assert(!removePackage("../bad", root, error));
    assert(unlink((plugin + "/index.html").c_str()) == 0);
    assert(symlink("../../secret.html", (plugin + "/index.html").c_str()) == 0);
    write(base + "/secret.html", "secret");
    assert(!readPluginAsset("plugin_gain", "index.html", root, asset, error));
    assert(!listPackages(root, installed, error));
    assert(!removePackage("plugin_gain", root, error));
    assert(unlink((plugin + "/index.html").c_str()) == 0);
    write(plugin + "/index.html", "<p>Gain</p>");
    assert(removePackage("plugin_gain", root, error));
    assert(!removePackage("plugin_gain", root, error));
    legacyInstalled("plugin_legacy");
    assert(listPackages(root, installed, error) && installed.empty() && error.empty());
    assert(!std::filesystem::exists(oldPlugin));
    assert(symlink("plugins", (base + "/alias").c_str()) == 0);
    assert(!listPackages(base + "/alias", installed, error));
    assert(!installPackage(bytes.data(), bytes.size(), base + "/alias", error));
    assert(unlink((root + "/.lock").c_str()) == 0);
    assert(symlink("../secret.html", (root + "/.lock").c_str()) == 0);
    assert(!listPackages(root, installed, error));
    assert(!installPackage(bytes.data(), bytes.size(), root, error));
    assert(unlink((root + "/.lock").c_str()) == 0);
    assert(symlink("../../secret.html", (root + "/plugin_gain").c_str()) == 0);
    assert(!installPackage(bytes.data(), bytes.size(), root, error));
    assert(!readPluginAsset("plugin_gain", "index.html", root, asset, error));
    assert(!removePackage("plugin_gain", root, error));
    assert(unlink((root + "/plugin_gain").c_str()) == 0);
    for (unsigned i = 0; i < kMaxInstalled; ++i) {
        const std::string id = "plugin_p" + std::to_string(i);
        auto archive = encode(entries(id));
        assert(installPackage(archive.data(), archive.size(), root, error));
    }
    assert(listPackages(root, installed, error) && installed.size() == kMaxInstalled);
    assert(!installPackage(bytes.data(), bytes.size(), root, error));
    for (const auto &item : installed) assert(removePackage(item.id, root, error));
    assert(listPackages(root, installed, error) && installed.empty());
    for (unsigned i = 0; i < 65; ++i) write(root + "/.stage-" + std::to_string(i), "");
    assert(!listPackages(root, installed, error));
    std::filesystem::remove_all(base);

    // Optional midi=0|1 package metadata field.
    PackageMetadata midiMeta{};
    assert(parseMetadata(header + "midi=1\nparam=g|Gain|0|2|1\n", midiMeta, error));
    assert(midiMeta.midi);
    assert(parseMetadata(header + "midi=0\nparam=g|Gain|0|2|1\n", midiMeta, error));
    assert(!midiMeta.midi);
    assert(!parseMetadata(header + "midi=2\nparam=g|Gain|0|2|1\n", midiMeta, error));
    assert(!parseMetadata(header + "midi=1\nmidi=1\nparam=g|Gain|0|2|1\n", midiMeta, error));
    return 0;
}
