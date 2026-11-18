//---------------------------------------------------------------------------
// Built-in replacement for PackinOne.dll (append data / archive packing
// protection plugin shipped with a family of commercial releases).
//
// The original DLL extends two global classes with members its subsystems
// need; games only call them after a successful `Plugins.link("PackinOne.dll")`
// (see data/sysscn/append_init.tjs):
//
//   Storages (append data subsystem):
//     Storages.isExistentDirectory(dir)  -> true/false (dir must end with '/')
//     Storages.dirlist(dir)              -> array of names, directories keep
//                                           their trailing '/' (same
//                                           semantics as dirlist.dll)
//
//   Scripts (packed save data subsystem):
//     Scripts.saveDataPack(file, data, info?, thumb?) -> Octet
//     Scripts.loadDataPack(file, opts?)               -> Dictionary or void
//     Scripts.makeDataPackDigest(data, seed, salt)    -> int
//     Scripts.makeDataPackThumb(thumb, ext, quality, component) -> Octet
//
// The original on-disk format ("TJS/4s0" magic; per-file seed; encrypted,
// LZ4-compressed payload) is
// NOT reproduced. Files written here use a self-consistent container
// ("K2DP" TLV tree, optionally prefixed by thumbnail image bytes and
// terminated by a "K2D1"+length footer) which round-trips through
// loadDataPack; loading an original-format file returns void (callers guard
// for that). The hash-name archive protection of the original DLL is also
// not implemented; archives protected that way still reduce to their error
// stub.
//---------------------------------------------------------------------------
#include "tp_stub.h"
#include "ncbind.hpp"
#include "tjsNative.h"
#include "tjsArray.h"
#include "tjsDictionary.h"
#include "BinaryStream.h"

#include <filesystem>
#include <vector>

#define NCB_MODULE_NAME TJS_W("PackinOne.dll")

namespace {

    //===========================================================================
    // Storages: isExistentDirectory / dirlist
    //===========================================================================

    //---------------------------------------------------------------------------
    // Storages.isExistentDirectory
    //---------------------------------------------------------------------------
    class tIsExistentDirectoryFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(numparams < 1)
                return TJS_E_BADPARAMCOUNT;

            ttstr dir(*param[0]);

            if(dir.GetLastChar() != TJS_W('/'))
                TVPThrowExceptionMessage(TJS_W("'/' must be specified at the "
                                               "end of given directory name."));

            // normalize, map to a locally accessible path, then hit the real
            // filesystem; archive-only names map to an empty local path
            dir = TVPNormalizeStorageName(dir);
            TVPGetLocalName(dir);
            const std::string &p = dir.AsNarrowStdString();
            if(result)
                *result =
                    static_cast<tjs_int>(std::filesystem::exists(p) &&
                                         std::filesystem::is_directory(p));

            return TJS_S_OK;
        }
    };

    //---------------------------------------------------------------------------
    // Storages.dirlist
    //---------------------------------------------------------------------------
    class tDirListFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(numparams < 1)
                return TJS_E_BADPARAMCOUNT;

            ttstr dir(*param[0]);

            if(dir.GetLastChar() != TJS_W('/'))
                TVPThrowExceptionMessage(TJS_W("'/' must be specified at the "
                                               "end of given directory name."));

            dir = TVPNormalizeStorageName(dir);

            // create the result Array object
            iTJSDispatch2 *array = TJSCreateArrayObject();
            if(!result)
                return TJS_S_OK;
            try {
                tTJSArrayNI *ni;
                array->NativeInstanceSupport(TJS_NIS_GETINSTANCE,
                                             TJSGetArrayClassID(),
                                             (iTJSNativeInstance **)&ni);
                TVPGetLocalName(dir);
                TVPGetLocalFileListAt(
                    dir, [ni](const ttstr &name, tTVPLocalFileInfo *s) {
                        if(s->Mode & (S_IFREG | S_IFDIR)) {
                            ni->Items.emplace_back(name);
                        }
                    });
                *result = tTJSVariant(array, array);
                array->Release();
            } catch(...) {
                array->Release();
                throw;
            }

            return TJS_S_OK;
        }
    };
    ;

    //===========================================================================
    // Scripts: DataPack serialization (self-consistent "K2DP" container)
    //===========================================================================

    // TLV value tags
    enum DataPackTag : tjs_uint8 {
        DPTAG_VOID = 0,
        DPTAG_INTEGER = 1,
        DPTAG_REAL = 2,
        DPTAG_STRING = 3,
        DPTAG_OCTET = 4,
        DPTAG_DICT = 5,
        DPTAG_ARRAY = 6,
    };

    constexpr tjs_uint8 DP_VERSION = 1;
    const char DP_BLOB_MAGIC[4] = { 'K', '2', 'D', 'P' }; // blob header
    const char DP_FOOTER_MAGIC[4] = { 'K', '2', 'D', '1' }; // file trailer

    void PutU32(std::vector<tjs_uint8> &out, tjs_uint32 v) {
        for(int i = 0; i < 4; i++)
            out.push_back((tjs_uint8)(v >> (i * 8)));
    }

    void PutU64(std::vector<tjs_uint8> &out, tjs_uint64 v) {
        for(int i = 0; i < 8; i++)
            out.push_back((tjs_uint8)(v >> (i * 8)));
    }

    bool GetU32(const tjs_uint8 *p, const tjs_uint8 *end, tjs_uint32 &v) {
        if(end - p < 4)
            return false;
        v = 0;
        for(int i = 0; i < 4; i++)
            v |= (tjs_uint32)(*p++) << (i * 8);
        return true;
    }

    bool GetU64(const tjs_uint8 *p, const tjs_uint8 *end, tjs_uint64 &v) {
        if(end - p < 8)
            return false;
        v = 0;
        for(int i = 0; i < 8; i++)
            v |= (tjs_uint64)(*p++) << (i * 8);
        return true;
    }

    //------------------------------------------------------------------------
    // member collection for dictionary serialization (EnumMembers callback)
    //------------------------------------------------------------------------
    struct DictPairCollector : public tTJSDispatch {
        std::vector<std::pair<ttstr, tTJSVariant>> Pairs;

        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;
            // params: [0]=name [1]=flags [2]=value (see scriptsEx getKeys)
            if(numparams >= 3 && param[0]->Type() == tvtString &&
               static_cast<tjs_uint32>(param[1]->AsInteger()) !=
                   TJS_HIDDENMEMBER) {
                Pairs.emplace_back(ttstr(*param[0]), *param[2]);
            }
            if(result)
                *result = true; // continue enumeration
            return TJS_S_OK;
        }
    };

    //------------------------------------------------------------------------
    // variant tree -> TLV
    //------------------------------------------------------------------------
    void WriteVariant(std::vector<tjs_uint8> &out, const tTJSVariant &v) {
        switch(v.Type()) {
            case tvtVoid:
                out.push_back(DPTAG_VOID);
                break;
            case tvtInteger: {
                out.push_back(DPTAG_INTEGER);
                PutU64(out, (tjs_uint64)v.AsInteger());
                break;
            }
            case tvtReal: {
                out.push_back(DPTAG_REAL);
                double d = v.AsReal();
                tjs_uint64 u;
                static_assert(sizeof(d) == sizeof(u),
                              "tjs_real must be 64-bit");
                memcpy(&u, &d, sizeof(u));
                PutU64(out, u);
                break;
            }
            case tvtString: {
                out.push_back(DPTAG_STRING);
                ttstr s(v);
                PutU32(out, (tjs_uint32)(s.length() * sizeof(tjs_char)));
                const tjs_uint8 *raw = (const tjs_uint8 *)s.c_str();
                out.insert(out.end(), raw, raw + s.length() * sizeof(tjs_char));
                break;
            }
            case tvtOctet: {
                out.push_back(DPTAG_OCTET);
                const tTJSVariantOctet *o = v.AsOctetNoAddRef();
                PutU32(out, o ? o->GetLength() : 0);
                if(o && o->GetLength())
                    out.insert(out.end(), o->GetData(),
                               o->GetData() + o->GetLength());
                break;
            }
            case tvtObject: {
                iTJSDispatch2 *obj = v.AsObjectNoAddRef();
                if(!obj) {
                    out.push_back(DPTAG_VOID);
                    break;
                }
                // array?
                tTJSArrayNI *ani = nullptr;
                if(TJS_SUCCEEDED(obj->NativeInstanceSupport(
                       TJS_NIS_GETINSTANCE, TJSGetArrayClassID(),
                       (iTJSNativeInstance **)&ani)) &&
                   ani) {
                    out.push_back(DPTAG_ARRAY);
                    PutU32(out, (tjs_uint32)ani->Items.size());
                    for(const tTJSVariant &item : ani->Items)
                        WriteVariant(out, item);
                    break;
                }
                // otherwise treat as dictionary
                DictPairCollector collector;
                tTJSVariantClosure closure(&collector);
                obj->EnumMembers(TJS_IGNOREPROP, &closure, nullptr);
                out.push_back(DPTAG_DICT);
                PutU32(out, (tjs_uint32)collector.Pairs.size());
                for(auto &pair : collector.Pairs) {
                    PutU32(
                        out,
                        (tjs_uint32)(pair.first.length() * sizeof(tjs_char)));
                    const tjs_uint8 *raw =
                        (const tjs_uint8 *)pair.first.c_str();
                    out.insert(out.end(), raw,
                               raw + pair.first.length() * sizeof(tjs_char));
                    WriteVariant(out, pair.second);
                }
                break;
            }
            default:
                out.push_back(DPTAG_VOID);
                break;
        }
    }

    //------------------------------------------------------------------------
    // TLV -> variant tree; returns false on malformed input
    //------------------------------------------------------------------------
    bool ReadVariant(const tjs_uint8 *&p, const tjs_uint8 *end,
                     tTJSVariant &out) {
        if(p >= end)
            return false;
        tjs_uint8 tag = *p++;
        switch(tag) {
            case DPTAG_VOID:
                out.Clear();
                return true;
            case DPTAG_INTEGER: {
                tjs_uint64 u;
                if(!GetU64(p, end, u))
                    return false;
                p += 8;
                out = tTJSVariant((tjs_int64)u);
                return true;
            }
            case DPTAG_REAL: {
                tjs_uint64 u;
                if(!GetU64(p, end, u))
                    return false;
                p += 8;
                double d;
                memcpy(&d, &u, sizeof(d));
                out = tTJSVariant((tjs_real)d);
                return true;
            }
            case DPTAG_STRING: {
                tjs_uint32 len;
                if(!GetU32(p, end, len) || (tjs_uint32)(end - p - 4) < len ||
                   len % sizeof(tjs_char))
                    return false;
                p += 4;
                out = tTJSVariant(
                    ttstr((const tjs_char *)p, len / sizeof(tjs_char)));
                p += len;
                return true;
            }
            case DPTAG_OCTET: {
                tjs_uint32 len;
                if(!GetU32(p, end, len) || (tjs_uint32)(end - p - 4) < len)
                    return false;
                p += 4;
                out = tTJSVariant(p, len);
                p += len;
                return true;
            }
            case DPTAG_DICT: {
                tjs_uint32 count;
                if(!GetU32(p, end, count))
                    return false;
                p += 4;
                iTJSDispatch2 *dict = TJSCreateDictionaryObject();
                if(!dict)
                    return false;
                for(tjs_uint32 i = 0; i < count; i++) {
                    tjs_uint32 klen;
                    if(!GetU32(p, end, klen) ||
                       (tjs_uint32)(end - p - 4) < klen ||
                       klen % sizeof(tjs_char)) {
                        dict->Release();
                        return false;
                    }
                    p += 4;
                    ttstr key((const tjs_char *)p, klen / sizeof(tjs_char));
                    p += klen;
                    tTJSVariant val;
                    if(!ReadVariant(p, end, val)) {
                        dict->Release();
                        return false;
                    }
                    dict->PropSet(TJS_MEMBERENSURE, key.c_str(), nullptr, &val,
                                  dict);
                }
                out = tTJSVariant(dict, dict);
                dict->Release();
                return true;
            }
            case DPTAG_ARRAY: {
                tjs_uint32 count;
                if(!GetU32(p, end, count))
                    return false;
                p += 4;
                iTJSDispatch2 *array = TJSCreateArrayObject();
                if(!array)
                    return false;
                for(tjs_uint32 i = 0; i < count; i++) {
                    tTJSVariant val;
                    if(!ReadVariant(p, end, val)) {
                        array->Release();
                        return false;
                    }
                    array->PropSetByNum(TJS_MEMBERENSURE, (tjs_int)i, &val,
                                        array);
                }
                out = tTJSVariant(array, array);
                array->Release();
                return true;
            }
            default:
                return false;
        }
    }

    //------------------------------------------------------------------------
    // whole-file read helper
    //---------------------------------------------------------------------------
    bool ReadStorageBytes(const ttstr &name, std::vector<tjs_uint8> &out) {
        out.clear();
        tTJSBinaryStream *st = nullptr;
        try {
            st =
                TVPCreateBinaryStreamForRead(TVPNormalizeStorageName(name), "");
            if(!st)
                return false;
            tjs_uint64 size = st->GetSize();
            out.resize((size_t)size);
            tjs_uint read = size ? st->Read(out.data(), (tjs_uint)size) : 0;
            if(read != size) {
                out.clear();
                delete st;
                return false;
            }
            delete st;
            return true;
        } catch(...) {
            delete st;
            return false;
        }
    }

    //------------------------------------------------------------------------
    // Scripts.saveDataPack(file, data, info?, thumb?) -> Octet
    //
    // File layout: [thumbnail image bytes if thumb given] [blob] [footer]
    //   blob   = "K2DP" u8(version) u32(tlv length) TLV
    //   footer = "K2D1" u32(blob length)
    // The footer keeps loadDataPack independent of any leading image bytes;
    // trailing bytes after PNG IEND / JPEG EOI are ignored by image decoders,
    // so thumbnail-bearing saves stay viewable images.
    //------------------------------------------------------------------------
    class tSaveDataPackFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(numparams < 2)
                return TJS_E_BADPARAMCOUNT;

            // build the TLV payload
            std::vector<tjs_uint8> tlv;
            WriteVariant(tlv, *param[1]);

            std::vector<tjs_uint8> blob;
            blob.insert(blob.end(), DP_BLOB_MAGIC, DP_BLOB_MAGIC + 4);
            blob.push_back(DP_VERSION);
            PutU32(blob, (tjs_uint32)tlv.size());
            blob.insert(blob.end(), tlv.begin(), tlv.end());

            // whole file image: optional thumbnail prefix + blob + footer
            std::vector<tjs_uint8> file;
            if(numparams >= 4 && param[3]->Type() != tvtVoid) {
                if(param[3]->Type() == tvtOctet) {
                    const tTJSVariantOctet *o = param[3]->AsOctetNoAddRef();
                    if(o && o->GetLength())
                        file.insert(file.end(), o->GetData(),
                                    o->GetData() + o->GetLength());
                } else if(param[3]->Type() == tvtString) {
                    std::vector<tjs_uint8> img;
                    if(ReadStorageBytes(ttstr(*param[3]), img))
                        file.insert(file.end(), img.begin(), img.end());
                }
            }
            file.insert(file.end(), blob.begin(), blob.end());
            file.insert(file.end(), DP_FOOTER_MAGIC, DP_FOOTER_MAGIC + 4);
            PutU32(file, (tjs_uint32)blob.size());

            // write the file
            ttstr name(TVPNormalizeStorageName(ttstr(*param[0])));
            tTJSBinaryStream *st = nullptr;
            try {
                st = TVPCreateBinaryStreamForWrite(name, "");
                if(!st)
                    TVPThrowExceptionMessage(TJS_W("cannot open file: %1"),
                                             name);
                st->Write(file.data(), (tjs_uint)file.size());
                delete st;
            } catch(...) {
                delete st;
                throw;
            }

            if(result)
                *result = tTJSVariant(file.data(), (tjs_uint)file.size());
            return TJS_S_OK;
        }
    };

    //------------------------------------------------------------------------
    // Scripts.loadDataPack(file, opts?) -> Dictionary/Array/... or void
    // opts (outeriv etc.) is accepted and ignored.
    //------------------------------------------------------------------------
    class tLoadDataPackFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(numparams < 1)
                return TJS_E_BADPARAMCOUNT;

            if(result)
                result->Clear();

            std::vector<tjs_uint8> file;
            if(!ReadStorageBytes(ttstr(*param[0]), file))
                return TJS_S_OK; // void

            if(file.size() < 8)
                return TJS_S_OK;

            // locate the footer
            const tjs_uint8 *begin = file.data();
            const tjs_uint8 *end = begin + file.size();
            const tjs_uint8 *foot = end - 8;
            if(memcmp(foot, DP_FOOTER_MAGIC, 4) != 0)
                return TJS_S_OK; // not ours; original "TJS/4s0" packs also end
                                 // here as void (unsupported, documented)
            tjs_uint32 blobLen;
            if(!GetU32(foot + 4, end, blobLen) ||
               (tjs_uint32)(foot - begin) < blobLen)
                return TJS_S_OK;
            const tjs_uint8 *blob = foot - blobLen;
            if(memcmp(blob, DP_BLOB_MAGIC, 4) != 0)
                return TJS_S_OK;
            const tjs_uint8 *p = blob + 4;
            if(p >= end || *p != DP_VERSION)
                return TJS_S_OK;
            p++;
            tjs_uint32 tlvLen;
            if(!GetU32(p, end, tlvLen) || (tjs_uint32)(end - p) < tlvLen)
                return TJS_S_OK;
            p += 4;
            const tjs_uint8 *tlvEnd = p + tlvLen;
            tTJSVariant out;
            if(!ReadVariant(p, tlvEnd, out) || p != tlvEnd)
                return TJS_S_OK;

            if(result)
                *result = out;
            return TJS_S_OK;
        }
    };

    //------------------------------------------------------------------------
    // Scripts.makeDataPackDigest(data, seed, salt) -> int
    // The original derives an encryption seed; we have no encryption, so the
    // input seed is echoed back (callers only feed it into saveDataPack's info,
    // which we ignore).
    //------------------------------------------------------------------------
    class tMakeDataPackDigestFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;
            if(result)
                result->Clear();
            if(numparams >= 2 && param[1]->Type() != tvtVoid)
                if(result)
                    *result = param[1]->AsInteger();
            return TJS_S_OK;
        }
    };

    //------------------------------------------------------------------------
    // Scripts.makeDataPackThumb(thumb, ext, quality, component) -> Octet
    // `thumb` may be a storage name (its bytes are passed through) or a Layer
    // (no pixel access from here — a 1x1 transparent PNG placeholder keeps the
    // save file a valid viewable image; thumbnails render as a dot).
    //------------------------------------------------------------------------
    class tMakeDataPackThumbFunction : public tTJSDispatch {
        // 1x1 transparent PNG
        static constexpr tjs_uint8 TINY_PNG[] = {
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00,
            0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F,
            0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41,
            0x54, 0x78, 0x9C, 0x62, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00,
            0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
        };

        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(numparams < 1)
                return TJS_E_BADPARAMCOUNT;

            if(result) {
                if(param[0]->Type() == tvtString) {
                    std::vector<tjs_uint8> img;
                    if(ReadStorageBytes(ttstr(*param[0]), img)) {
                        *result = tTJSVariant(img.data(), (tjs_uint)img.size());
                        return TJS_S_OK;
                    }
                }
                *result = tTJSVariant(TINY_PNG, (tjs_uint)sizeof(TINY_PNG));
            }
            return TJS_S_OK;
        }
    };

} // namespace

//---------------------------------------------------------------------------
// Attach members to the global Storages / Scripts native classes on link
//---------------------------------------------------------------------------
static void PostRegistCallback() {
    iTJSDispatch2 *global = TVPGetScriptDispatch();
    if(!global)
        return;

    // Storages
    tTJSVariant storages;
    tjs_error hr =
        global->PropGet(0, TJS_W("Storages"), nullptr, &storages, global);
    if(TJS_SUCCEEDED(hr)) {
        auto *cls = static_cast<tTJSNativeClass *>(storages.AsObjectNoAddRef());
        if(cls) {
            TJSNativeClassRegisterNCM(cls, TJS_W("isExistentDirectory"),
                                      new tIsExistentDirectoryFunction(),
                                      cls->getClassName().c_str(), nitMethod,
                                      TJS_STATICMEMBER);
            TJSNativeClassRegisterNCM(
                cls, TJS_W("dirlist"), new tDirListFunction(),
                cls->getClassName().c_str(), nitMethod, TJS_STATICMEMBER);
        }
    }

    // Scripts
    tTJSVariant scripts;
    hr = global->PropGet(0, TJS_W("Scripts"), nullptr, &scripts, global);
    if(TJS_SUCCEEDED(hr)) {
        auto *cls = static_cast<tTJSNativeClass *>(scripts.AsObjectNoAddRef());
        if(cls) {
            TJSNativeClassRegisterNCM(
                cls, TJS_W("saveDataPack"), new tSaveDataPackFunction(),
                cls->getClassName().c_str(), nitMethod, TJS_STATICMEMBER);
            TJSNativeClassRegisterNCM(
                cls, TJS_W("loadDataPack"), new tLoadDataPackFunction(),
                cls->getClassName().c_str(), nitMethod, TJS_STATICMEMBER);
            TJSNativeClassRegisterNCM(cls, TJS_W("makeDataPackDigest"),
                                      new tMakeDataPackDigestFunction(),
                                      cls->getClassName().c_str(), nitMethod,
                                      TJS_STATICMEMBER);
            TJSNativeClassRegisterNCM(cls, TJS_W("makeDataPackThumb"),
                                      new tMakeDataPackThumbFunction(),
                                      cls->getClassName().c_str(), nitMethod,
                                      TJS_STATICMEMBER);
        }
    }

    global->Release();
}
NCB_POST_REGIST_CALLBACK(PostRegistCallback);
