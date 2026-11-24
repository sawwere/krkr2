//---------------------------------------------------------------------------
// Original PackinOne "loadDataPack" container reader.
//
// Container layout ("TJS/4s0" little-endian / "TJS\4s0" big-endian):
//   u8[4] magic "TJS/" or "TJS\"
//   u8    'n' (stored) or '4' (LZ4-compressed)
//   u8[3] "s0\0"
//   u32   seed (per-file encryption key source)
//   u16   cryptmode (1..6; 0 = plain)
//   u16   ivsize
//   u8[n] IV
//   ...   payload (crypt filter output, then chunked LZ4, then variant
//         archive)
//
// Layer stack: header -> stream crypt filter -> chunked LZ4 -> variant
// archive. The crypt filter derives a 32-byte key with keyed Blake2s (the
// parameter block selects a 32-byte digest with a 4-byte key: fanout 1,
// depth 1), seeds a complemented ChaCha state with the key, the XXH32 hash
// of the IV and the seed, and extends each 64-byte block to factor*16 words
// with a xorshift32 generator (zero words fall back to a hash-derived
// constant). Chunked LZ4 frames every compressed block with a little-endian
// u16 length; matches may reach back into the previous 64 KiB of decoded
// output. The variant archive interleaves one check byte per value (an LFSR
// stream seeded from the file seed) and ends with a 32-bit trailer check.
//
// The byte-level primitives (Xxh32, CryptFilter, DecodePackToPlain,
// DecodeChunkedLz4) are exposed for the unit test, which validates them
// against vectors produced with the independent Python decoder kept in
// docs/investigations/packinone-cipher/.
//---------------------------------------------------------------------------
#ifndef KRKR2_PACKINONE_DATAPACK_H
#define KRKR2_PACKINONE_DATAPACK_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace TJS {
class tTJSVariant;
}

namespace OriginalPack {

    // XXH32 (the xxhash 32-bit variant, as called by the original DLL)
    uint32_t Xxh32(const void *data, size_t len, uint32_t seed);

    // Blake2s-256 keyed with the 4-byte little-endian seed, over the IV
    void MakePackKey(uint32_t seed, const void *iv, size_t ivlen,
                     uint8_t out[32]);

    // The stream crypt filter; Transform is its own inverse (XOR keystream)
    class CryptFilter {
    public:
        CryptFilter(uint32_t seed, const void *iv, size_t ivlen,
                    unsigned mode);
        void Transform(void *data, size_t size);

    private:
        void Fill();
        uint32_t State[16];
        unsigned Rounds;
        unsigned Factor;
        std::vector<uint8_t> Buffer;
        size_t Position = 0;
        uint64_t Counter = 0;
        uint32_t Fallback;
    };

    // Decode the u16-length framed LZ4 chunk stream. Matches may reference
    // the previous 64 KiB of decoded output. Throws std::runtime_error on
    // malformed framing.
    void DecodeChunkedLz4(const uint8_t *src, size_t size,
                          std::vector<uint8_t> &out);

    struct ArchiveMeta {
        bool BigEndian = false;
        bool Compressed = false;
        uint32_t Seed = 0;
        unsigned CryptMode = 0;
        std::vector<uint8_t> IV;
    };

    // Parse the container up to the decompressed plaintext. `outeriv` (from
    // the loadDataPack options) replaces the embedded IV when non-empty.
    // Throws std::runtime_error on malformed input.
    void DecodePackToPlain(const uint8_t *data, size_t size,
                           const std::vector<uint8_t> *outeriv,
                           ArchiveMeta &meta, std::vector<uint8_t> &plain);

    // Variant archive -> TJS variant tree. Returns true when both the
    // per-value check-byte stream and the trailer match (a parse error
    // throws). Type 1 (null object) values decode to void, which TJS2 has
    // no separate variant for; the produced layer metadata contains none.
    bool ReadVariantArchive(const uint8_t *data, size_t size, uint32_t seed,
                            bool bigendian, TJS::tTJSVariant &out);

    // Full Scripts.loadDataPack decode. Throws std::runtime_error on
    // malformed input, and on a failed integrity check when !nocheck.
    void DecodeOriginalPack(const uint8_t *data, size_t size,
                            const std::vector<uint8_t> *outeriv, bool nocheck,
                            TJS::tTJSVariant &out);

} // namespace OriginalPack

#endif
