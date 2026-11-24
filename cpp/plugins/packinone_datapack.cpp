//---------------------------------------------------------------------------
// Original PackinOne "loadDataPack" container reader -- implementation.
// See packinone_datapack.h for the container layout and the cipher summary.
//---------------------------------------------------------------------------
#include "packinone_datapack.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "tp_stub.h"
#include "tjsArray.h"
#include "tjsDictionary.h"

namespace OriginalPack {
namespace {

    [[noreturn]] void Malformed() {
        throw std::runtime_error("malformed data-pack data");
    }

    uint32_t LoadLE(const uint8_t *p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
            ((uint32_t)p[3] << 24);
    }

    void StoreLE(uint8_t *p, uint32_t value) {
        for(unsigned i = 0; i < 4; i++)
            p[i] = (uint8_t)(value >> (i * 8));
    }

    uint32_t RotateLeft(uint32_t value, unsigned count) {
        return (value << count) | (value >> (32 - count));
    }

    uint32_t Reverse32(uint32_t value) {
        return (value >> 24) | ((value >> 8) & 0x0000ff00u) |
            ((value << 8) & 0x00ff0000u) | (value << 24);
    }

    uint64_t Reverse64(uint64_t value) {
        return ((uint64_t)Reverse32((uint32_t)value) << 32) |
            Reverse32((uint32_t)(value >> 32));
    }

    //=======================================================================
    // XXH32
    //=======================================================================
    constexpr uint32_t XxhP1 = 2654435761u;
    constexpr uint32_t XxhP2 = 2246822519u;
    constexpr uint32_t XxhP3 = 3266489917u;
    constexpr uint32_t XxhP4 = 668265263u;
    constexpr uint32_t XxhP5 = 374761393u;

    constexpr uint32_t XxhRotl(uint32_t v, unsigned r) {
        return r == 0 ? v : ((v << r) | (v >> (32 - r)));
    }

    uint32_t XxhReadLE(const uint8_t *p) { return LoadLE(p); }

    //=======================================================================
    // Blake2s-256 (parameter block: digest 32 bytes, key 4 bytes)
    //=======================================================================
    constexpr uint32_t BlakeIV[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                      0xa54ff53a, 0x510e527f, 0x9b05688c,
                                      0x1f83d9ab, 0x5be0cd19 };

    constexpr uint8_t BlakeSchedule[10][16] = {
        { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
        { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
        { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
        { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
        { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
        { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
        { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
        { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
        { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
        { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 }
    };

    class Blake2s {
        uint32_t Hash[8];
        uint8_t Buffer[64] = {};
        size_t Used = 0;
        uint64_t Count = 0;

        void Compress(bool final) {
            uint32_t m[16];
            uint32_t v[16];
            for(unsigned i = 0; i < 16; i++)
                m[i] = LoadLE(Buffer + 4 * i);
            memcpy(v, Hash, sizeof(v));
            memcpy(v + 8, BlakeIV, sizeof(BlakeIV));
            v[12] ^= (uint32_t)Count;
            v[13] ^= (uint32_t)(Count >> 32);
            if(final)
                v[14] = ~v[14];
            auto mix = [&](unsigned a, unsigned b, unsigned c, unsigned d,
                           uint32_t x, uint32_t y) {
                v[a] += v[b] + x;
                v[d] = (v[d] ^ v[a]) >> 16 | ((v[d] ^ v[a]) << 16);
                v[c] += v[d];
                v[b] = (v[b] ^ v[c]) >> 12 | ((v[b] ^ v[c]) << 20);
                v[a] += v[b] + y;
                v[d] = (v[d] ^ v[a]) >> 8 | ((v[d] ^ v[a]) << 24);
                v[c] += v[d];
                v[b] = (v[b] ^ v[c]) >> 7 | ((v[b] ^ v[c]) << 25);
            };
            for(const auto &s : BlakeSchedule) {
                mix(0, 4, 8, 12, m[s[0]], m[s[1]]);
                mix(1, 5, 9, 13, m[s[2]], m[s[3]]);
                mix(2, 6, 10, 14, m[s[4]], m[s[5]]);
                mix(3, 7, 11, 15, m[s[6]], m[s[7]]);
                mix(0, 5, 10, 15, m[s[8]], m[s[9]]);
                mix(1, 6, 11, 12, m[s[10]], m[s[11]]);
                mix(2, 7, 8, 13, m[s[12]], m[s[13]]);
                mix(3, 4, 9, 14, m[s[14]], m[s[15]]);
            }
            for(unsigned i = 0; i < 8; i++)
                Hash[i] ^= v[i] ^ v[i + 8];
        }

    public:
        Blake2s() {
            memcpy(Hash, BlakeIV, sizeof(Hash));
            // 32-byte digest, four-byte key, fanout=1, depth=1
            Hash[0] ^= 0x01010420;
        }

        void Update(const void *input, size_t size) {
            const uint8_t *bytes = (const uint8_t *)input;
            while(size) {
                if(Used == sizeof(Buffer)) {
                    Count += sizeof(Buffer);
                    Compress(false);
                    Used = 0;
                }
                size_t take =
                    std::min(size, sizeof(Buffer) - Used);
                memcpy(Buffer + Used, bytes, take);
                Used += take;
                bytes += take;
                size -= take;
            }
        }

        void Final(uint8_t out[32]) {
            Count += Used;
            memset(Buffer + Used, 0, sizeof(Buffer) - Used);
            Compress(true);
            for(unsigned i = 0; i < 8; i++)
                StoreLE(out + 4 * i, Hash[i]);
        }
    };

    //=======================================================================
    // Variant archive reader: bounds-checked cursor over the plaintext
    //=======================================================================
    struct Cursor {
        const uint8_t *P;
        const uint8_t *End;
        bool BigEndian;
        bool Fail = false;

        void Raw(void *dst, size_t n) {
            if(Fail || (size_t)(End - P) < n) {
                Fail = true;
                return;
            }
            if(dst)
                memcpy(dst, P, n);
            P += n;
        }

        uint8_t Byte() {
            uint8_t v = 0;
            Raw(&v, 1);
            return v;
        }

        uint16_t U16() {
            uint8_t b[2] = {};
            Raw(b, 2);
            return (uint16_t)(b[0] | (b[1] << 8));
        }

        uint32_t U32() {
            uint8_t b[4] = {};
            Raw(b, 4);
            uint32_t v = LoadLE(b);
            return BigEndian ? Reverse32(v) : v;
        }

        int32_t I32() { return (int32_t)U32(); }

        uint64_t U64() {
            uint8_t b[8] = {};
            Raw(b, 8);
            uint64_t v = 0;
            for(unsigned i = 0; i < 8; i++)
                v |= (uint64_t)b[i] << (i * 8);
            return BigEndian ? Reverse64(v) : v;
        }

        int64_t I64() { return (int64_t)U64(); }

        double Real() {
            uint64_t bits = U64();
            double value;
            static_assert(sizeof(value) == sizeof(bits), "tjs_real size");
            memcpy(&value, &bits, sizeof(value));
            return value;
        }

        void String(ttstr &value) {
            // i32 code-unit count + UTF-16 code units
            int32_t count = I32();
            if(Fail || count <= 0) {
                value.Clear();
                return;
            }
            std::vector<tjs_char> buffer((size_t)count);
            Raw(buffer.data(), (size_t)count * sizeof(tjs_char));
            if(!Fail)
                value = ttstr(buffer.data(), (tjs_int)count);
        }

        void Bytes(std::vector<uint8_t> &value) {
            value.clear();
            uint32_t remaining = U32();
            while(!Fail && remaining) {
                uint8_t tmp[4096];
                size_t count = std::min<size_t>(remaining, sizeof(tmp));
                Raw(tmp, count);
                if(!Fail) {
                    value.insert(value.end(), tmp, tmp + count);
                    remaining -= (uint32_t)count;
                }
            }
        }
    };

    // The per-value check-byte stream: a 24-bit LFSR seeded from the file
    // seed. Type 0 values consume no LFSR step; every other value advances
    // it once. A mismatch latches Status to -1 (parsing continues).
    struct TypeChecker {
        int Status = 1;
        uint8_t X, Y, Z;

        explicit TypeChecker(uint32_t seed) :
            X((uint8_t)(seed ^ (seed >> 24))), Y((uint8_t)(seed >> 8)),
            Z((uint8_t)(seed >> 16)) {}

        uint8_t Advance() {
            const uint8_t value = (uint8_t)(X ^ (2 * X));
            X = Y;
            Y = Z;
            Z = (uint8_t)(value ^ Z ^ ((Z ^ (value >> 2)) >> 3));
            return Z;
        }

        uint8_t GetTypeCheck(uint8_t type) {
            if(!Status)
                return 0;
            return type ? Advance() : Z;
        }

        void CheckType(uint8_t actual, uint8_t expected) {
            if(!Status || actual == expected)
                return;
            Status = -1;
        }

        void AdvanceThree() {
            Advance();
            Advance();
            Advance();
        }

        uint32_t GetStateValue() const {
            if(!Status)
                return 0;
            return ((uint32_t)X << 16) | ((uint32_t)Y << 8) | Z;
        }
    };

    void ReadVariant(Cursor &c, TypeChecker &checker, tTJSVariant &result);

    void ReadArray(Cursor &c, TypeChecker &checker, tTJSVariant &result) {
        const int32_t count = c.I32();
        iTJSDispatch2 *array = TJSCreateArrayObject();
        if(!array)
            throw std::runtime_error("out of memory");
        try {
            tTJSVariant value;
            for(int32_t index = 0; index < count && !c.Fail; index++) {
                value.Clear();
                ReadVariant(c, checker, value);
                array->PropSetByNum(TJS_MEMBERENSURE | TJS_IGNOREPROP,
                                    (tjs_int)index, &value, array);
            }
            result = tTJSVariant(array, array);
        } catch(...) {
            array->Release();
            throw;
        }
        array->Release();
    }

    void ReadDictionary(Cursor &c, TypeChecker &checker, tTJSVariant &result) {
        const int32_t count = c.I32();
        iTJSDispatch2 *dictionary = TJSCreateDictionaryObject();
        if(!dictionary)
            throw std::runtime_error("out of memory");
        try {
            tTJSVariantClosure closure(dictionary, dictionary);
            tTJSVariant value;
            ttstr key;
            for(int32_t index = 0; index < count && !c.Fail; index++) {
                key.Clear();
                value.Clear();
                c.String(key);
                ReadVariant(c, checker, value);
                closure.PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP,
                                key.c_str(), key.GetHint(), &value, nullptr);
            }
            result = tTJSVariant(dictionary, dictionary);
        } catch(...) {
            dictionary->Release();
            throw;
        }
        dictionary->Release();
    }

    void ReadVariant(Cursor &c, TypeChecker &checker, tTJSVariant &result) {
        result.Clear();
        const uint8_t type = c.Byte();
        const uint8_t check = c.Byte();
        checker.CheckType(check, checker.GetTypeCheck(type));
        if(c.Fail)
            return;
        switch(type) {
            case 0: // void
                return;
            case 1: // null object; TJS2 has no distinct variant for it
                return;
            case 2: { // string
                ttstr value;
                c.String(value);
                if(!c.Fail)
                    result = value;
                return;
            }
            case 3: { // octet
                std::vector<uint8_t> value;
                c.Bytes(value);
                if(!c.Fail)
                    result = tTJSVariant(value.data(),
                                         (tjs_uint)value.size());
                return;
            }
            case 4: // integer
                result = tTJSVariant(c.I64());
                return;
            case 5: // real
                result = tTJSVariant(c.Real());
                return;
            case 0x81: // array
                ReadArray(c, checker, result);
                return;
            case 0xc1: // dictionary
                ReadDictionary(c, checker, result);
                return;
            default:
                Malformed();
        }
    }

} // namespace

    //=======================================================================
    // Exported primitives
    //=======================================================================

    uint32_t Xxh32(const void *data, size_t len, uint32_t seed) {
        const uint8_t *p = (const uint8_t *)data;
        size_t i = 0;
        uint32_t h;
        if(len >= 16) {
            uint32_t v1 = seed + XxhP1 + XxhP2;
            uint32_t v2 = seed + XxhP2;
            uint32_t v3 = seed;
            uint32_t v4 = seed - XxhP1;
            while(i + 16 <= len) {
                v1 = XxhRotl(v1 + XxhReadLE(p + i) * XxhP2, 13) * XxhP3;
                v2 = XxhRotl(v2 + XxhReadLE(p + i + 4) * XxhP3, 17) * XxhP4;
                v3 = XxhRotl(v3 + XxhReadLE(p + i + 8) * XxhP1, 13) * XxhP3;
                v4 = XxhRotl(v4 + XxhReadLE(p + i + 12) * XxhP5, 17) * XxhP1;
                i += 16;
            }
            h = XxhRotl(v1, 1) + XxhRotl(v2, 7) + XxhRotl(v3, 12) +
                XxhRotl(v4, 18);
        } else {
            h = seed + XxhP5;
        }
        while(i + 4 <= len) {
            h = XxhRotl(h + XxhReadLE(p + i) * XxhP3, 17) * XxhP4;
            i += 4;
        }
        while(i < len) {
            h = XxhRotl(h + p[i] * XxhP5, 11) * XxhP3;
            i++;
        }
        h ^= h >> 15;
        h *= XxhP2;
        h ^= h >> 13;
        h *= XxhP3;
        h ^= h >> 16;
        return h;
    }

    void MakePackKey(uint32_t seed, const void *iv, size_t ivlen,
                     uint8_t out[32]) {
        Blake2s hash;
        uint8_t keyblock[64] = {};
        StoreLE(keyblock, seed);
        hash.Update(keyblock, sizeof(keyblock));
        hash.Update(iv, ivlen);
        hash.Final(out);
    }

    // Complemented ChaCha block: the state words enter the block builder
    // bitwise-complemented and the input state (their complement) is added
    // afterwards, i.e. output = words_after + words_before.
    static void ChaChaBlock(const uint32_t complemented[16], unsigned rounds,
                            uint32_t *output) {
        uint32_t words[16];
        for(unsigned i = 0; i < 16; i++)
            words[i] = ~complemented[i];
        auto quarter = [&](unsigned a, unsigned b, unsigned c, unsigned d) {
            words[a] += words[b];
            words[d] = RotateLeft(words[d] ^ words[a], 16);
            words[c] += words[d];
            words[b] = RotateLeft(words[b] ^ words[c], 12);
            words[a] += words[b];
            words[d] = RotateLeft(words[d] ^ words[a], 8);
            words[c] += words[d];
            words[b] = RotateLeft(words[b] ^ words[c], 7);
        };
        for(unsigned round = 0; round < rounds; round += 2) {
            quarter(0, 4, 8, 12);
            quarter(1, 5, 9, 13);
            quarter(2, 6, 10, 14);
            quarter(3, 7, 11, 15);
            quarter(0, 5, 10, 15);
            quarter(1, 6, 11, 12);
            quarter(2, 7, 8, 13);
            quarter(3, 4, 9, 14);
        }
        for(unsigned i = 0; i < 16; i++)
            output[i] = words[i] + ~complemented[i];
    }

    CryptFilter::CryptFilter(uint32_t seed, const void *iv, size_t ivlen,
                             unsigned mode) {
        static constexpr unsigned ModeRounds[] = { 8, 12, 20, 8, 12, 20 };
        static constexpr unsigned ModeFactors[] = { 16, 8, 4, 1, 1, 1 };
        if(mode < 1 || mode > 6)
            throw std::runtime_error("unsupported data-pack crypt mode");
        Rounds = ModeRounds[mode - 1];
        Factor = ModeFactors[mode - 1];
        Buffer.resize(64 * Factor);
        Position = Buffer.size();
        uint8_t key[32];
        MakePackKey(seed, iv, ivlen, key);
        static const uint8_t Constants[] = "expand 32-byte k";
        for(unsigned i = 0; i < 4; i++)
            State[i] = ~LoadLE(Constants + 4 * i);
        for(unsigned i = 0; i < 8; i++)
            State[i + 4] = ~LoadLE(key + 4 * i);
        const uint32_t ivhash = Xxh32(iv, ivlen, seed);
        State[12] = ~uint32_t(0);
        State[13] = ~uint32_t(0);
        State[14] = ~ivhash;
        State[15] = ~seed;
        Fallback =
            ivhash != seed ? ivhash ^ seed : (seed ? seed : ~uint32_t(0));
    }

    void CryptFilter::Fill() {
        State[12] = ~(uint32_t)Counter;
        State[13] = ~(uint32_t)(Counter >> 32);
        ++Counter;
        uint32_t words[256];
        ChaChaBlock(State, Rounds, words);
        for(unsigned i = 16; i < Factor * 16; i++) {
            uint32_t value = words[i - 16];
            value ^= value << 13;
            value ^= value >> 17;
            value ^= value << 5;
            words[i] = value ? value : Fallback;
        }
        for(unsigned i = 0; i < Factor * 16; i++)
            StoreLE(Buffer.data() + 4 * i, words[i]);
        Position = 0;
    }

    void CryptFilter::Transform(void *data, size_t size) {
        auto *bytes = (uint8_t *)data;
        while(size) {
            if(Position == Buffer.size())
                Fill();
            const size_t take = std::min(size, Buffer.size() - Position);
            for(size_t i = 0; i < take; i++)
                bytes[i] ^= Buffer[Position + i];
            Position += take;
            bytes += take;
            size -= take;
        }
    }

    void DecodeChunkedLz4(const uint8_t *src, size_t size,
                          std::vector<uint8_t> &out) {
        out.clear();
        size_t pos = 0;
        while(pos + 2 <= size) {
            const size_t clen = src[pos] | ((size_t)src[pos + 1] << 8);
            pos += 2;
            if(clen == 0)
                break;
            if(pos + clen > size)
                Malformed();
            // matches may reach back into the previous 64 KiB of output
            const size_t dictLen =
                out.size() > 65536 ? out.size() - 65536 : 0;
            const size_t base = out.size();
            out.resize(base + clen * 4 + 4096);
            uint8_t *dst = out.data() + base;
            size_t dlen = out.size() - base;
            const uint8_t *block = src + pos;
            size_t i = 0;
            while(i < clen) {
                const uint8_t token = block[i++];
                size_t lit = token >> 4;
                if(lit == 15) {
                    uint8_t b;
                    do {
                        if(i >= clen)
                            Malformed();
                        b = block[i++];
                        lit += b;
                    } while(b == 255);
                }
                if(lit) {
                    if(i + lit > clen)
                        Malformed();
                    if(lit > dlen) {
                        const size_t written = dst - (out.data() + base);
                        out.resize(out.size() + (lit - dlen) + 4096);
                        dst = out.data() + base + written;
                        dlen = out.size() - base - written;
                    }
                    memcpy(dst, block + i, lit);
                    dst += lit;
                    dlen -= lit;
                    i += lit;
                }
                if(i >= clen)
                    break;
                if(i + 2 > clen)
                    Malformed();
                const size_t offset =
                    block[i] | ((size_t)block[i + 1] << 8);
                i += 2;
                size_t mlen = token & 0xF;
                if(mlen == 15) {
                    uint8_t b;
                    do {
                        if(i >= clen)
                            Malformed();
                        b = block[i++];
                        mlen += b;
                    } while(b == 255);
                }
                mlen += 4;
                const size_t produced = dst - (out.data() + base);
                if(offset == 0 || offset > base + produced)
                    Malformed();
                if(mlen > dlen) {
                    out.resize(out.size() + (mlen - dlen) + 4096);
                    dst = out.data() + base + produced;
                    dlen = out.size() - base - produced;
                }
                // byte-by-byte: the match may overlap its own output
                const uint8_t *m =
                    out.data() + (base + produced) - offset;
                for(size_t k = 0; k < mlen; k++)
                    *dst++ = m[k];
                dlen -= mlen;
            }
            out.resize(base + (dst - (out.data() + base)));
            pos += clen;
        }
    }

    void DecodePackToPlain(const uint8_t *data, size_t size,
                           const std::vector<uint8_t> *outeriv,
                           ArchiveMeta &meta, std::vector<uint8_t> &plain) {
        if(size < 16)
            Malformed();
        if(!memcmp(data, "TJS/", 4))
            meta.BigEndian = false;
        else if(!memcmp(data, "TJS\\", 4))
            meta.BigEndian = true;
        else
            Malformed();
        if(data[5] != 's' || data[6] != '0' || data[7] != 0 ||
           (data[4] != 'n' && data[4] != '4'))
            Malformed();
        meta.Compressed = data[4] == '4';
        meta.Seed = LoadLE(data + 8);
        meta.CryptMode = (uint16_t)data[12] | ((uint16_t)data[13] << 8);
        const size_t ivsize =
            (size_t)((uint16_t)data[14] | ((uint16_t)data[15] << 8));
        if(16 + ivsize > size)
            Malformed();
        meta.IV.assign(data + 16, data + 16 + ivsize);
        const uint8_t *payload = data + 16 + ivsize;
        const size_t payloadsize = size - 16 - ivsize;
        plain.assign(payload, payload + payloadsize);
        if(meta.CryptMode) {
            const std::vector<uint8_t> &iv =
                (outeriv && !outeriv->empty()) ? *outeriv : meta.IV;
            CryptFilter filter(meta.Seed, iv.data(), iv.size(),
                               meta.CryptMode);
            filter.Transform(plain.data(), plain.size());
        }
        if(meta.Compressed) {
            std::vector<uint8_t> decompressed;
            DecodeChunkedLz4(plain.data(), plain.size(), decompressed);
            plain.swap(decompressed);
        }
    }

    bool ReadVariantArchive(const uint8_t *data, size_t size, uint32_t seed,
                            bool bigendian, tTJSVariant &out) {
        TypeChecker checker(seed);
        Cursor c{ data, data + size, bigendian, false };
        ReadVariant(c, checker, out);
        if(c.Fail)
            Malformed();
        const uint32_t actual = c.U32();
        checker.AdvanceThree();
        uint32_t expected = checker.GetStateValue();
        if(bigendian)
            expected = Reverse32(expected);
        if(c.Fail)
            Malformed();
        return checker.Status >= 0 && actual == expected;
    }

    void DecodeOriginalPack(const uint8_t *data, size_t size,
                            const std::vector<uint8_t> *outeriv, bool nocheck,
                            tTJSVariant &out) {
        ArchiveMeta meta;
        std::vector<uint8_t> plain;
        DecodePackToPlain(data, size, outeriv, meta, plain);
        out.Clear();
        const bool check =
            ReadVariantArchive(plain.data(), plain.size(), meta.Seed,
                               meta.BigEndian, out);
        if(!nocheck && !check)
            throw std::runtime_error("data-pack check failed");
    }

} // namespace OriginalPack
