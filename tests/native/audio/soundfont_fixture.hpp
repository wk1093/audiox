#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace soundfont_test {
using Bytes = std::vector<uint8_t>;
inline void word(Bytes &b, unsigned v) { b.push_back(v & 255); b.push_back((v >> 8) & 255); }
inline void dword(Bytes &b, unsigned v) { word(b, v); word(b, v >> 16); }
inline void text(Bytes &b, const std::string &s, size_t width) {
    for (size_t i = 0; i < width; ++i) b.push_back(i < s.size() ? s[i] : 0);
}
inline void chunk(Bytes &out, const char *id, const Bytes &data) {
    text(out, id, 4);
    dword(out, data.size());
    out.insert(out.end(), data.begin(), data.end());
}
inline Bytes font(size_t infoBytes = 0) {
    Bytes samples;
    for (unsigned i = 0; i < 2048 + 46; ++i)
        word(samples, i < 2048 ? uint16_t(int16_t(20000 * std::sin(i * 6.283185307179586 / 128))) : 0);
    Bytes sdta;
    text(sdta, "sdta", 4);
    chunk(sdta, "smpl", samples);
    Bytes phdr;
    for (unsigned i = 0; i < 3; ++i) {
        text(phdr, i == 2 ? "EOP" : i ? "Test Sine 2" : "Test Sine", 20);
        word(phdr, i == 1 ? 1 : 0); word(phdr, 0); word(phdr, i);
        dword(phdr, 0); dword(phdr, 0); dword(phdr, 0);
    }
    Bytes pbag, pgen;
    for (unsigned i = 0; i < 3; ++i) {
        word(pbag, i); word(pbag, 0);
        word(pgen, i < 2 ? 41 : 0); word(pgen, 0);
    }
    Bytes inst;
    text(inst, "Sine", 20); word(inst, 0);
    text(inst, "EOI", 20); word(inst, 1);
    Bytes ibag;
    word(ibag, 0); word(ibag, 0); word(ibag, 3); word(ibag, 0);
    Bytes igen;
    word(igen, 38); word(igen, uint16_t(int16_t(-6000)));
    word(igen, 54); word(igen, 1);
    word(igen, 53); word(igen, 0);
    word(igen, 0); word(igen, 0);
    Bytes shdr;
    text(shdr, "Sine", 20);
    dword(shdr, 0); dword(shdr, 2048); dword(shdr, 0); dword(shdr, 2048);
    dword(shdr, 48000); shdr.push_back(69); shdr.push_back(0);
    word(shdr, 0); word(shdr, 1);
    text(shdr, "EOS", 20);
    shdr.resize(92, 0);
    Bytes pdta;
    text(pdta, "pdta", 4);
    chunk(pdta, "phdr", phdr); chunk(pdta, "pbag", pbag); chunk(pdta, "pmod", Bytes(10));
    chunk(pdta, "pgen", pgen); chunk(pdta, "inst", inst); chunk(pdta, "ibag", ibag);
    chunk(pdta, "imod", Bytes(10)); chunk(pdta, "igen", igen); chunk(pdta, "shdr", shdr);
    Bytes body;
    text(body, "sfbk", 4);
    if (infoBytes) {
        Bytes info;
        text(info, "INFO", 4);
        info.resize(4 + infoBytes + (infoBytes & 1), 0);
        chunk(body, "LIST", info);
    }
    chunk(body, "LIST", sdta); chunk(body, "LIST", pdta);
    Bytes result;
    chunk(result, "RIFF", body);
    return result;
}
}
