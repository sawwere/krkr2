//
// Unit tests for the built-in PackinOne.dll replacement: the original
// loadDataPack container primitives (XXH32, keyed Blake2s, crypt filter,
// chunked LZ4) and a full decode of a synthetic .pbd fixture.
//
// The vectors were produced with the independent Python decoder kept in
// docs/investigations/packinone-cipher/ (validated against every shipped
// sprite pack of the reference game); tests/test_files/packinone/sample.pbd
// was generated with the matching encoder (the cipher keystream is its own
// inverse, LZ4 chunks are literal-only blocks).
//
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "lz4.h"
#include "packinone_datapack.h"
#include "test_config.h"
#include "tp_stub.h"

using namespace OriginalPack;

namespace {

std::vector<uint8_t> ReadFile(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    REQUIRE(f != nullptr);
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0)
        data.insert(data.end(), buf, buf + n);
    fclose(f);
    return data;
}

std::vector<uint8_t> Hex(const std::string &hex) {
    std::vector<uint8_t> out;
    for(size_t i = 0; i + 1 < hex.size(); i += 2)
        out.push_back((uint8_t)std::stoul(hex.substr(i, 2), nullptr, 16));
    return out;
}

} // namespace

TEST_CASE("packinone XXH32") {
    REQUIRE(Xxh32("abc", 3, 0) == 0xd8585054u);
    REQUIRE(Xxh32("hello", 5, 12345) == 0xb61151c2u);
}

TEST_CASE("packinone Blake2s key derivation") {
    // blake2s-256 keyed with the 4-byte seed, over the 32-byte IV
    const uint32_t seed = 0x30537371u;
    uint8_t iv[32];
    for(unsigned i = 0; i < 32; i++)
        iv[i] = (uint8_t)i;
    uint8_t key[32];
    MakePackKey(seed, iv, sizeof(iv), key);
    static const uint8_t expected[32] = {
        0xd0, 0xb5, 0x77, 0xa5, 0x3a, 0x05, 0x6a, 0x8e, 0x42, 0x9f, 0xc2,
        0xdb, 0x08, 0xb5, 0x20, 0xfc, 0x18, 0xea, 0xdb, 0x0e, 0x5e, 0x87,
        0xa5, 0xbc, 0x94, 0x75, 0x3a, 0xbb, 0x8e, 0x30, 0x54, 0xd4
    };
    REQUIRE(memcmp(key, expected, 32) == 0);
}

TEST_CASE("packinone crypt filter keystream") {
    // mode 1: 8 ChaCha rounds, 16x keystream extension per 64-byte block
    const uint32_t seed = 0x30537371u;
    uint8_t iv[32];
    for(unsigned i = 0; i < 32; i++)
        iv[i] = (uint8_t)i;
    CryptFilter filter(seed, iv, sizeof(iv), 1);
    std::vector<uint8_t> data(256, 0);
    filter.Transform(data.data(), data.size());
    static const char expected[] =
        "333eccaab41731e24102a463b4b12d50d0d997ec276525e8b996382d3f43f2d0"
        "c2137b984c4ceba209c8e38535c4adc136be179620d159eb1e40cee714202833"
        "765e438c370d39d85725669e99157325c69217e2874bb5d48e801ac2d501288a"
        "a3f666ba5d9637a77859b060a04c405c1e95f85b5e8acafef8687fd6a1cb7dd2"
        "b05b3016f8ae6dca11ee510359d9c2bfc106a419c53977c5eb386ad35c7f4ec8"
        "ba3be6f2c3887fea57fa72180aaf58efd34735625eaea25f48dc6e57851a320a"
        "73f78cb501b5e08958fae9ec8deed8799f25f1b6a294be6bd048951a4e6d1af3"
        "324fbd87704b9b77ab003fa096d88bad341427932a0644475bdd1410b4583165";
    REQUIRE(Hex(expected) == data);
    // the keystream XOR is its own inverse (fresh filter: position 0)
    CryptFilter inverse(seed, iv, sizeof(iv), 1);
    inverse.Transform(data.data(), data.size());
    REQUIRE(data == std::vector<uint8_t>(256, 0));
}

TEST_CASE("packinone chunked LZ4 against liblz4") {
    // compress random-ish data with liblz4's dictionary-chained stream and
    // decode it with the u16-framed chunk decoder
    std::mt19937 rng(1234);
    std::vector<uint8_t> plain;
    plain.reserve(100000);
    for(size_t i = 0; i < 100000; i++)
        plain.push_back((uint8_t)(rng() % (i < 1000 ? 256 : 16))); // compressible tail
    // chunked compression over contiguous sources: the stream keeps its own
    // rolling dictionary, exactly like the sequential writer of the original
    // format
    std::vector<uint8_t> framed;
    LZ4_stream_t *stream = LZ4_createStream();
    REQUIRE(stream != nullptr);
    for(size_t ofs = 0; ofs < plain.size(); ofs += 4096) {
        const size_t take = std::min<size_t>(4096, plain.size() - ofs);
        std::vector<uint8_t> packed(LZ4_compressBound((int)take) + 2);
        const int clen = LZ4_compress_fast_continue(
            stream, (const char *)plain.data() + ofs,
            (char *)packed.data() + 2, (int)take, (int)packed.size() - 2, 1);
        REQUIRE(clen > 0);
        packed.resize((size_t)clen + 2);
        packed[0] = (uint8_t)(clen & 0xff);
        packed[1] = (uint8_t)(clen >> 8);
        framed.insert(framed.end(), packed.begin(), packed.end());
    }
    LZ4_freeStream(stream);
    framed.insert(framed.end(), { 0, 0 }); // terminator

    std::vector<uint8_t> decoded;
    REQUIRE_NOTHROW(DecodeChunkedLz4(framed.data(), framed.size(), decoded));
    REQUIRE(decoded == plain);
}

TEST_CASE("packinone original container decode") {
    const auto file = ReadFile(TEST_FILES_PATH "/packinone/sample.pbd");
    REQUIRE(file.size() >= 16);
    REQUIRE(memcmp(file.data(), "TJS/", 4) == 0);

    ArchiveMeta meta;
    std::vector<uint8_t> plain;
    REQUIRE_NOTHROW(
        DecodePackToPlain(file.data(), file.size(), nullptr, meta, plain));
    REQUIRE(meta.Seed == 0x30537371u);
    REQUIRE(meta.CryptMode == 1);
    REQUIRE(meta.Compressed);
    REQUIRE(meta.IV.size() == 32);

    tTJSVariant root;
    bool check = false;
    REQUIRE_NOTHROW(check = ReadVariantArchive(plain.data(), plain.size(),
                                               meta.Seed, meta.BigEndian,
                                               root));
    REQUIRE(check);
    REQUIRE(root.Type() == TJS::tvtObject);

    // root: array of 3 dicts; [0] carries width/height only
    iTJSDispatch2 *array = root.AsObjectNoAddRef();
    REQUIRE(array != nullptr);
    auto get = [&](iTJSDispatch2 *obj, tjs_int index) {
        tTJSVariant v;
        REQUIRE(TJS_SUCCEEDED(
            obj->PropGetByNum(TJS_MEMBERMUSTEXIST, index, &v, obj)));
        return v;
    };
    auto getmember = [&](iTJSDispatch2 *obj, const tjs_char *name) {
        tTJSVariant v;
        REQUIRE(TJS_SUCCEEDED(
            obj->PropGet(TJS_MEMBERMUSTEXIST, name, nullptr, &v, obj)));
        return v;
    };
    tTJSVariant countv;
    array->PropGet(0, TJS_W("count"), nullptr, &countv, array);
    REQUIRE((tjs_int)countv == 3);

    tTJSVariant head = get(array, 0);
    REQUIRE(head.Type() == TJS::tvtObject);
    REQUIRE((tjs_int64)getmember(head.AsObjectNoAddRef(), TJS_W("width")) == 100);
    REQUIRE((tjs_int64)getmember(head.AsObjectNoAddRef(), TJS_W("height")) == 50);
    {
        tTJSVariant v;
        REQUIRE(head.AsObjectNoAddRef()->PropGet(TJS_MEMBERMUSTEXIST,
                                                 TJS_W("layer_type"), nullptr,
                                                 &v, nullptr) ==
                TJS_E_MEMBERNOTFOUND);
    }

    tTJSVariant layer = get(array, 1);
    iTJSDispatch2 *lobj = layer.AsObjectNoAddRef();
    REQUIRE(ttstr(getmember(lobj, TJS_W("name"))) ==
            ttstr(TJS_W("テスト")));
    REQUIRE((tjs_int64)getmember(lobj, TJS_W("layer_id")) == 7);
    REQUIRE((tjs_int64)getmember(lobj, TJS_W("layer_type")) == 0);
    REQUIRE((double)getmember(lobj, TJS_W("left")) == 3.5);
    REQUIRE((tjs_int64)getmember(lobj, TJS_W("top")) == -2);
    REQUIRE((tjs_int64)getmember(lobj, TJS_W("opacity")) == 255);
    auto blob = getmember(lobj, TJS_W("blob"));
    REQUIRE(blob.Type() == TJS::tvtOctet);
    const tTJSVariantOctet *o = blob.AsOctetNoAddRef();
    REQUIRE(o->GetLength() == 4);
    REQUIRE(memcmp(o->GetData(), "\x01\x02\x03\xff", 4) == 0);

    tTJSVariant folder = get(array, 2);
    iTJSDispatch2 *fobj = folder.AsObjectNoAddRef();
    tTJSVariant children = getmember(fobj, TJS_W("children"));
    REQUIRE(children.Type() == TJS::tvtObject);
    iTJSDispatch2 *carr = children.AsObjectNoAddRef();
    REQUIRE((tjs_int64)getmember(carr, TJS_W("count")) == 5);
    REQUIRE((tjs_int64)get(carr, 0) == 1);
    REQUIRE((tjs_int64)get(carr, 1) == 2);
    REQUIRE(get(carr, 2).Type() == TJS::tvtVoid);
    REQUIRE(get(carr, 3).Type() == TJS::tvtVoid); // null object -> void
    REQUIRE((double)get(carr, 4) == 0.25);
    REQUIRE(ttstr(getmember(fobj, TJS_W("note"))).length() == 0);
    REQUIRE((tjs_int64)getmember(fobj, TJS_W("layer_type")) == 2);

    // full path with check enforcement
    tTJSVariant full;
    REQUIRE_NOTHROW(DecodeOriginalPack(file.data(), file.size(), nullptr,
                                       false, full));
    // tampered payload must fail the check and throw
    std::vector<uint8_t> broken = file;
    broken[60] ^= 0x40; // payload byte
    tTJSVariant bad;
    REQUIRE_THROWS_AS(DecodeOriginalPack(broken.data(), broken.size(), nullptr,
                                         false, bad),
                      std::runtime_error);
}
