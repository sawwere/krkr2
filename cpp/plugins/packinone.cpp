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
// loadDataPack reads two container formats: the original plugin's own
// "TJS/4s0" pack (per-file seed, Blake2s/ChaCha crypt filter, chunked LZ4,
// check-byte variant archive — decoded in packinone_datapack.cpp), and a
// self-consistent "K2DP" container written by saveDataPack here (TLV tree,
// optionally prefixed by thumbnail image bytes and terminated by a
// "K2D1"+length footer). Unrecognized data returns void (callers guard for
// that). The hash-name archive protection of the original DLL is not
// implemented; archives protected that way still reduce to their error stub.
//---------------------------------------------------------------------------
#include "tp_stub.h"
#include "ncbind.hpp"
#include "tjsNative.h"
#include "tjsArray.h"
#include "tjsDictionary.h"
#include "BinaryStream.h"
#include "GraphicsLoaderIntf.h"
#include "impl/LayerImpl.h"
#include "packinone_datapack.h"

#include <algorithm>
#include <filesystem>
#include <vector>

#include "platform/CCFileUtils.h"
#include "platform/CCImage.h"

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
    // Storages.saveOctet(file, octet): write octet bytes to storage.
    // krkrz core API missing from this port; the game's voice-index save
    // (voicemode.tjs store) ends with it — without it the pack octet was
    // computed but never written.
    class tSaveOctetFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;
            if(numparams < 2)
                return TJS_E_BADPARAMCOUNT;
            if(result)
                result->Clear();
            if(param[1]->Type() != tvtOctet)
                return TJS_E_INVALIDPARAM;
            const tTJSVariantOctet *o = param[1]->AsOctetNoAddRef();
            tjs_uint size = o ? o->GetLength() : 0;
            ttstr name(TVPNormalizeStorageName(ttstr(*param[0])));
            tTJSBinaryStream *st = nullptr;
            try {
                st = TVPCreateBinaryStreamForWrite(name, "");
                if(!st)
                    TVPThrowExceptionMessage(TJS_W("cannot open file: %1"),
                                             name);
                if(size)
                    st->Write(o->GetData(), size);
                delete st;
                st = nullptr;
            } catch(...) {
                delete st;
                throw;
            }
            return TJS_S_OK;
        }
    };

    // Storages.loadOctet(file) -> Octet: read the whole storage into an
    // octet (krkrz core API).
    class tLoadOctetFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;
            if(numparams < 1)
                return TJS_E_BADPARAMCOUNT;
            std::vector<tjs_uint8> file;
            if(ReadStorageBytes(ttstr(*param[0]), file))
                *result = tTJSVariant(file.data(), (tjs_uint)file.size());
            else if(result)
                result->Clear();
            return TJS_S_OK;
        }
    };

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
    // opts may carry `nocheck` (bool) and `outeriv` (string or octet) which
    // replaces the embedded IV of an original-format pack.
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

            bool nocheck = false;
            std::vector<tjs_uint8> outeriv;
            if(numparams >= 2 && param[1]->Type() == tvtObject) {
                iTJSDispatch2 *opts = param[1]->AsObjectNoAddRef();
                tTJSVariant v;
                if(opts && TJS_SUCCEEDED(opts->PropGet(
                               TJS_MEMBERMUSTEXIST, TJS_W("nocheck"), nullptr,
                               &v, opts)))
                    nocheck = v.Type() != tvtVoid && v.AsInteger() != 0;
                if(opts && TJS_SUCCEEDED(opts->PropGet(
                               TJS_MEMBERMUSTEXIST, TJS_W("outeriv"), nullptr,
                               &v, opts))) {
                    if(v.Type() == tvtOctet) {
                        const tTJSVariantOctet *o = v.AsOctetNoAddRef();
                        if(o && o->GetLength())
                            outeriv.assign(o->GetData(),
                                           o->GetData() + o->GetLength());
                    } else if(v.Type() == tvtString) {
                        // the original converts a string option to its
                        // UTF-16 bytes including the terminator
                        ttstr s(v);
                        const tjs_uint8 *raw = (const tjs_uint8 *)s.c_str();
                        outeriv.assign(
                            raw, raw + (s.length() + 1) * sizeof(tjs_char));
                    }
                }
            }

            std::vector<tjs_uint8> file;
            if(!ReadStorageBytes(ttstr(*param[0]), file))
                return TJS_S_OK; // void

            // original-format pack ("TJS/" / "TJS\" magic)
            if(file.size() >= 16 && (memcmp(file.data(), "TJS/", 4) == 0 ||
                                     memcmp(file.data(), "TJS\\", 4) == 0)) {
                try {
                    tTJSVariant out;
                    OriginalPack::DecodeOriginalPack(
                        file.data(), file.size(),
                        outeriv.empty() ? nullptr : &outeriv, nocheck, out);
                    if(result)
                        *result = out;
                } catch(const std::exception &e) {
                    TVPThrowExceptionMessage(TJS_W("%1"), ttstr(e.what()));
                }
                return TJS_S_OK;
            }

            if(file.size() < 8)
                return TJS_S_OK;

            // locate the footer
            const tjs_uint8 *begin = file.data();
            const tjs_uint8 *end = begin + file.size();
            const tjs_uint8 *foot = end - 8;
            if(memcmp(foot, DP_FOOTER_MAGIC, 4) != 0)
                return TJS_S_OK; // not ours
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
    // `thumb` may be a storage name (its bytes are passed through) or a
    // Layer (screenshot of the primary layer taken by the caller): the
    // layer pixels are encoded to PNG/JPG via cocos Image.
    //------------------------------------------------------------------------
    class tMakeDataPackThumbFunction : public tTJSDispatch {
        // 1x1 transparent PNG fallback
        static constexpr tjs_uint8 TINY_PNG[] = {
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00,
            0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F,
            0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0B, 0x49, 0x44, 0x41,
            0x54, 0x78, 0xDA, 0x63, 0x60, 0x00, 0x02, 0x00, 0x00, 0x05,
            0x00, 0x01, 0xE9, 0xFA, 0xDC, 0xD8, 0x00, 0x00, 0x00, 0x00,
            0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
        };

        // encode a layer's main image as PNG/JPG; cocos Image has no
        // in-memory encoder, so round-trip through one temp file
        static bool EncodeLayerThumbnail(iTJSDispatch2 *obj,
                                         const ttstr &ext,
                                         std::vector<tjs_uint8> &out) {
            tTJSNI_Layer *ni = tTJSNI_Layer::FromObject(obj);
            tTVPBaseTexture *img = ni ? ni->GetMainImage() : nullptr;
            if(!img)
                return false;
            tjs_uint width = img->GetWidth();
            tjs_uint height = img->GetHeight();
            if(!width || !height)
                return false;
            tjs_int pitch = img->GetPitchBytes();
            const tjs_uint8 *base = (const tjs_uint8 *)img->GetScanLine(0);
            if(!base)
                return false;
            // pixel packing is 0xAABBGGRR (R in the low byte), which is
            // exactly RGBA8888 byte order in memory
            std::vector<tjs_uint8> rgba((size_t)width * height * 4);
            for(tjs_uint y = 0; y < height; y++)
                memcpy(&rgba[(size_t)y * width * 4], base + (size_t)y * pitch,
                       (size_t)width * 4);

            cocos2d::Image image;
            if(!image.initWithRawData(rgba.data(), (ssize_t)rgba.size(),
                                      (int)width, (int)height, 8,
                                      /*preMulti*/ false))
                return false;

            std::string sext = ext.AsStdString();
            std::transform(sext.begin(), sext.end(), sext.begin(),
                           [](unsigned char c) { return (char)tolower(c); });
            const char *suffix =
                (sext == "jpg" || sext == "jpeg") ? "jpg" : "png";
            auto *fu = cocos2d::FileUtils::getInstance();
            std::string path =
                fu->getWritablePath() + "krkr2_thumbtmp." + suffix;
            fu->removeFile(path);
            if(!image.saveToFile(path, /*isToRGB*/ false))
                return false;
            cocos2d::Data data = fu->getDataFromFile(path);
            fu->removeFile(path);
            if(data.isNull() || data.getSize() == 0)
                return false;
            out.assign(data.getBytes(), data.getBytes() + data.getSize());
            return true;
        }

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
                } else if(param[0]->Type() == tvtObject) {
                    ttstr ext(TJS_W("png"));
                    if(numparams >= 2 && param[1]->Type() == tvtString)
                        ext = ttstr(*param[1]);
                    std::vector<tjs_uint8> encoded;
                    if(EncodeLayerThumbnail(param[0]->AsObjectNoAddRef(), ext,
                                            encoded)) {
                        *result = tTJSVariant(encoded.data(),
                                              (tjs_uint)encoded.size());
                        return TJS_S_OK;
                    }
                }
                *result = tTJSVariant(TINY_PNG, (tjs_uint)sizeof(TINY_PNG));
            }
            return TJS_S_OK;
        }
    };

    //===========================================================================
    // Layer: alpha-movie frame post-processing helpers
    //
    // This engine family's movies are "alpha movies": the codec decodes the
    // frame into a layer bitmap of double size — the top (or left) half is
    // the RGB content, the bottom (or right) half carries the per-pixel mask
    // in its BLUE channel. The game's GFX_Movie.tjs halves the layer's
    // display size (bitmap only ever grows; see ImageLayerSizeChanged) and
    // then, per frame, converts the mask with one of these.
    //===========================================================================

    // Layer.fillAlpha(value = 255): set the alpha channel of the whole layer
    // bitmap, preserving RGB. Used for fully opaque movie frames.
    //
    // Implementation note: read-modify-write through the CPU cache plus a
    // bulk tTVPBaseTexture::Update upload. Raw GetScanLineForWrite loops are
    // not reliable here — on GL/Metal render backends the writes only land
    // in a CPU-side cache and the GPU texture is not refreshed until some
    // later engine draw, while immediate reads (getMaskPixel) see stale data.
    // Pixel packing throughout is 0xAABBGGRR (R in the low byte; blue is
    // (p >> 16) & 0xff, alpha (p >> 24) & 0xff — per TVP_REVRGB in
    // iTVPBaseBitmap::SetPointMain and the setMaskPixel round-trip).
    static void ModifyLayerImage(tTJSNI_Layer *ni,
                                 void (*fn)(tjs_uint32 *row, tjs_uint width,
                                            tjs_uint y, void *ctx),
                                 void *ctx) {
        tTVPBaseTexture *img = ni ? ni->GetMainImage() : nullptr;
        if(!img)
            return;
        tjs_uint width = img->GetWidth();
        tjs_uint height = img->GetHeight();
        if(!width || !height)
            return;
        tjs_int pitch = img->GetPitchBytes();
        std::vector<tjs_uint32> buf((size_t)width * height);
        const tjs_uint8 *base = (const tjs_uint8 *)img->GetScanLine(0);
        if(base) {
            for(tjs_uint y = 0; y < height; y++)
                memcpy(&buf[(size_t)y * width], base + (size_t)y * pitch,
                       (size_t)width * 4);
        }
        for(tjs_uint y = 0; y < height; y++)
            fn(&buf[(size_t)y * width], width, y, ctx);
        img->Update(buf.data(), (unsigned int)(width * 4), 0, 0, (tjs_int)width,
                    (tjs_int)height);
        ni->SetImageModified(true);
        ni->UpdateByScript();
    }

    class tFillAlphaFunction : public tTJSDispatch {
        static void ApplyRow(tjs_uint32 *row, tjs_uint width, tjs_uint y,
                             void *ctx) {
            tjs_uint32 alpha = *(tjs_uint32 *)ctx;
            for(tjs_uint x = 0; x < width; x++)
                row[x] = (row[x] & 0x00ffffff) | (alpha << 24);
        }

    public:
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(result)
                result->Clear();

            tjs_uint32 alpha = 255;
            if(numparams >= 1 && param[0]->Type() != tvtVoid)
                alpha = static_cast<tjs_uint32>(param[0]->AsInteger()) & 0xff;

            ModifyLayerImage(tTJSNI_Layer::FromObject(objthis), ApplyRow,
                             &alpha);
            return TJS_S_OK;
        }
    };

    // Layer.copyBottomBlueToTopAlpha(): the layer bitmap is W x 2H — copy
    // the BLUE channel of each bottom-half pixel into the ALPHA channel of
    // the corresponding top-half pixel (embedded movie mask).
    class tCopyBottomBlueToTopAlphaFunction : public tTJSDispatch {
    public:
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(result)
                result->Clear();

            tTJSNI_Layer *ni = tTJSNI_Layer::FromObject(objthis);
            tTVPBaseTexture *img = ni ? ni->GetMainImage() : nullptr;
            if(!img)
                return TJS_S_OK;

            tjs_uint width = img->GetWidth();
            tjs_uint height = img->GetHeight();
            if(height < 2)
                return TJS_S_OK;
            tjs_uint top = height / 2;
            tjs_int pitch = img->GetPitchBytes();
            std::vector<tjs_uint32> buf((size_t)width * height);
            const tjs_uint8 *base = (const tjs_uint8 *)img->GetScanLine(0);
            if(base) {
                for(tjs_uint y = 0; y < height; y++)
                    memcpy(&buf[(size_t)y * width], base + (size_t)y * pitch,
                           (size_t)width * 4);
            }
            for(tjs_uint y = 0; y < top; y++) {
                const tjs_uint32 *src = &buf[(size_t)(top + y) * width];
                tjs_uint32 *dst = &buf[(size_t)y * width];
                for(tjs_uint x = 0; x < width; x++) {
                    tjs_uint32 a = (src[x] >> 16) & 0xff; // blue channel
                    dst[x] = (dst[x] & 0x00ffffff) | (a << 24);
                }
            }
            img->Update(buf.data(), (unsigned int)(width * 4), 0, 0,
                        (tjs_int)width, (tjs_int)height);
            ni->SetImageModified(true);
            ni->UpdateByScript();
            return TJS_S_OK;
        }
    };

    // Layer.copyRightBlueToLeftAlpha(): the layer bitmap is 2W x H — copy
    // the BLUE channel of each right-half pixel into the ALPHA channel of
    // the corresponding left-half pixel.
    class tCopyRightBlueToLeftAlphaFunction : public tTJSDispatch {
        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(result)
                result->Clear();

            tTJSNI_Layer *ni = tTJSNI_Layer::FromObject(objthis);
            tTVPBaseTexture *img = ni ? ni->GetMainImage() : nullptr;
            if(!img)
                return TJS_S_OK;

            tjs_uint width = img->GetWidth();
            tjs_uint height = img->GetHeight();
            if(width < 2)
                return TJS_S_OK;
            tjs_uint left = width / 2;
            tjs_int pitch = img->GetPitchBytes();
            std::vector<tjs_uint32> buf((size_t)width * height);
            const tjs_uint8 *base = (const tjs_uint8 *)img->GetScanLine(0);
            if(base) {
                for(tjs_uint y = 0; y < height; y++)
                    memcpy(&buf[(size_t)y * width], base + (size_t)y * pitch,
                           (size_t)width * 4);
            }
            for(tjs_uint y = 0; y < height; y++) {
                tjs_uint32 *row = &buf[(size_t)y * width];
                for(tjs_uint x = 0; x < left; x++) {
                    tjs_uint32 a = (row[left + x] >> 16) & 0xff; // blue channel
                    row[x] = (row[x] & 0x00ffffff) | (a << 24);
                }
            }
            img->Update(buf.data(), (unsigned int)(width * 4), 0, 0,
                        (tjs_int)width, (tjs_int)height);
            ni->SetImageModified(true);
            ni->UpdateByScript();
            return TJS_S_OK;
        }
    };

    // Layer.clipAlphaRect(x, y, srcLayer, sx, sy, w, h, mode = 0):
    // Clip this layer with the mask carried by srcLayer's ALPHA channel,
    // over this layer's current clip rectangle. Same operation as the
    // layerExBTOA plugin's member (cpp/plugins/layerExBTOA.cpp, ported from
    // its public sources; docs/reference/plugins.md), which games that link
    // PackinOne.dll instead never get, so it is provided here too:
    //
    //   for every pixel p of the clip rectangle:
    //     a = p inside the rect and the source ? alpha of the source pixel
    //                                        : mode (only when 0..255)
    //     normal layer:   p.alpha = inside ? p.alpha * a / 255 : a
    //     ltAddAlpha:     every channel of p is multiplied by a / 255
    //
    // `mode` is what the pixels outside the rect get: the default 0 erases
    // them, 255 leaves them alone, and a value outside 0..255 (or none)
    // leaves the outside untouched. With the rect and the clip rectangle not
    // overlapping, the whole clip rectangle gets mode.
    //
    // These semantics were also read from the shipped PackinOne.dll
    // (callback 0x100390d0: ltAddAlpha branch, per-pixel helper 0x1002cfc0,
    // rect clip 0x1002cd20, region = clipLeft/clipTop/clipWidth/clipHeight
    // through 0x1002f530). Do not re-derive them from the call site: every
    // mask these games ship (image/facemask.png for the face window, image/
    // cutin/*_mask*.png for the cutins) is white RGB with the shape in
    // alpha, so an earlier blue-channel reading inverted the clip and put a
    // full-screen opaque white rectangle over every character line.
    //
    // The game calls it from AffineLayer.onPaint as
    //   super.clipAlphaRect(cx, cy, _clipImage, 0, 0, iw, ih, 0)
    // with the mask layer made by loadClipImage; cx/cy may be negative for
    // off-screen cutins.
    class tClipAlphaRectFunction : public tTJSDispatch {
        // c * a / 255, with the original's rounding
        static tjs_uint32 Multiply(tjs_uint32 c, tjs_uint32 a) {
            const tjs_uint32 v = c * a;
            return (v + (v >> 7)) >> 8;
        }

        tjs_error FuncCall(tjs_uint32 flag, const tjs_char *membername,
                           tjs_uint32 *hint, tTJSVariant *result,
                           tjs_int numparams, tTJSVariant **param,
                           iTJSDispatch2 *objthis) override {
            if(membername)
                return TJS_E_MEMBERNOTFOUND;

            if(result)
                result->Clear();

            if(numparams < 7)
                return TJS_E_BADPARAMCOUNT;

            tTJSNI_Layer *dni = tTJSNI_Layer::FromObject(objthis);
            tTJSNI_Layer *sni =
                tTJSNI_Layer::FromObject(param[2]->AsObjectNoAddRef());
            tTVPBaseTexture *dst = dni ? dni->GetMainImage() : nullptr;
            tTVPBaseTexture *src = sni ? sni->GetMainImage() : nullptr;
            if(!dst || !src)
                return TJS_S_OK;

            // 64-bit intermediates: the rect may lie far outside both images
            const tjs_int64 x = static_cast<tjs_int32>(param[0]->AsInteger());
            const tjs_int64 y = static_cast<tjs_int32>(param[1]->AsInteger());
            const tjs_int64 sx = static_cast<tjs_int32>(param[3]->AsInteger());
            const tjs_int64 sy = static_cast<tjs_int32>(param[4]->AsInteger());
            const tjs_int64 w = static_cast<tjs_int32>(param[5]->AsInteger());
            const tjs_int64 h = static_cast<tjs_int32>(param[6]->AsInteger());
            if(w <= 0 || h <= 0)
                return TJS_S_OK;

            tjs_int64 mode = -1;
            if(numparams >= 8 && param[7]->Type() != tvtVoid)
                mode = param[7]->AsInteger();
            const bool hasMode = mode >= 0 && mode <= 255;

            const tjs_int64 dW = dst->GetWidth(), dH = dst->GetHeight();
            const tjs_int64 sW = src->GetWidth(), sH = src->GetHeight();

            // the region worked on: this layer's clip rectangle, within the
            // image (the rect is given in layer coordinates)
            const tjs_int64 left = std::max<tjs_int64>(0, dni->GetClipLeft());
            const tjs_int64 top = std::max<tjs_int64>(0, dni->GetClipTop());
            const tjs_int64 right =
                std::min<tjs_int64>(dW,
                                    static_cast<tjs_int64>(dni->GetClipLeft()) +
                                        dni->GetClipWidth());
            const tjs_int64 bottom =
                std::min<tjs_int64>(dH,
                                    static_cast<tjs_int64>(dni->GetClipTop()) +
                                        dni->GetClipHeight());
            if(left >= right || top >= bottom)
                return TJS_S_OK;

            // where the rect, the clip rectangle and the source image meet
            const tjs_int64 x0 = std::max({ left, x, x - sx });
            const tjs_int64 y0 = std::max({ top, y, y - sy });
            const tjs_int64 x1 = std::min({ right, x + w, x + sW - sx });
            const tjs_int64 y1 = std::min({ bottom, y + h, y + sH - sy });
            const bool overlaps = x0 < x1 && y0 < y1;
            if(!overlaps && !hasMode)
                return TJS_S_OK; // nothing to clip by, outside left alone

            const tjs_int dPitch = dst->GetPitchBytes();
            const tjs_int sPitch = src->GetPitchBytes();
            const tjs_uint8 *sbase = (const tjs_uint8 *)src->GetScanLine(0);
            if(!sbase)
                return TJS_S_OK;

            // snapshot the mask's alpha over the overlap (read-only; also
            // correct when the source is this very layer)
            std::vector<tjs_uint8> mask;
            if(overlaps) {
                mask.resize(static_cast<size_t>(x1 - x0) * (y1 - y0));
                size_t index = 0;
                for(tjs_int64 row = y0; row < y1; ++row) {
                    const tjs_uint32 *srow =
                        (const tjs_uint32 *)(sbase +
                                             static_cast<size_t>(sy + row - y) *
                                                 sPitch);
                    for(tjs_int64 col = x0; col < x1; ++col)
                        mask[index++] =
                            static_cast<tjs_uint8>(srow[sx + col - x] >> 24);
                }
            }

            // copy the image out, transform it, and upload it back in one
            // piece: a plain GetScanLineForWrite loop is not seen by the GPU
            // texture on GL/Metal backends (see ModifyLayerImage), and the
            // whole-image rectangle avoids the partial-rectangle path of the
            // backend's Update
            std::vector<tjs_uint32> dbuf(static_cast<size_t>(dW) * dH);
            const tjs_uint8 *dbase = (const tjs_uint8 *)dst->GetScanLine(0);
            if(!dbase)
                return TJS_S_OK;
            for(tjs_int64 row = 0; row < dH; row++)
                memcpy(&dbuf[static_cast<size_t>(row) * dW],
                       dbase + static_cast<size_t>(row) * dPitch,
                       static_cast<size_t>(dW) * 4);

            const bool additive = dni->GetType() == ltAddAlpha;
            const tjs_int64 drawLeft = hasMode ? left : x0;
            const tjs_int64 drawTop = hasMode ? top : y0;
            const tjs_int64 drawRight = hasMode ? right : x1;
            const tjs_int64 drawBottom = hasMode ? bottom : y1;
            const tjs_uint32 outside = static_cast<tjs_uint32>(mode);
            for(tjs_int64 row = drawTop; row < drawBottom; ++row) {
                tjs_uint32 *drow = &dbuf[static_cast<size_t>(row) * dW];
                for(tjs_int64 col = drawLeft; col < drawRight; ++col) {
                    const bool inside = overlaps && col >= x0 && col < x1 &&
                        row >= y0 && row < y1;
                    const tjs_uint32 a = inside
                        ? mask[static_cast<size_t>(row - y0) * (x1 - x0) +
                               (col - x0)]
                        : outside;
                    const tjs_uint32 pixel = drow[col];
                    if(additive) {
                        // premultiplied color has to follow the alpha
                        tjs_uint32 value = 0;
                        for(int shift = 0; shift < 32; shift += 8)
                            value |= Multiply((pixel >> shift) & 255, a)
                                << shift;
                        drow[col] = value;
                    } else {
                        const tjs_uint32 alpha =
                            inside ? Multiply(pixel >> 24, a) : a;
                        drow[col] = (pixel & 0x00ffffff) | (alpha << 24);
                    }
                }
            }

            dst->Update(dbuf.data(), static_cast<unsigned int>(dW * 4), 0, 0,
                        static_cast<tjs_int>(dW), static_cast<tjs_int>(dH));
            dni->SetImageModified(true);
            dni->UpdateByScript();
            return TJS_S_OK;
        }
    };

    // System.fetchImageSize(storage) -> [width, height] or void
    // Used by the game's scale-image loader to pre-size layers without a
    // full graphic load. Implemented with a full TVPLoadGraphic decode into
    // a scratch bitmap (header-only probing would need per-format parsers).
    class tFetchImageSizeFunction : public tTJSDispatch {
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

            try {
                ttstr name = TVPNormalizeStorageName(ttstr(*param[0]));
                tTVPBaseTexture bmp(1, 1);
                TVPLoadGraphic(&bmp, name, 0, 0, 0, glmNormal);
                iTJSDispatch2 *array = TJSCreateArrayObject();
                if(array) {
                    tTJSVariant w((tjs_int64)bmp.GetWidth());
                    tTJSVariant h((tjs_int64)bmp.GetHeight());
                    array->PropSetByNum(TJS_MEMBERENSURE, 0, &w, array);
                    array->PropSetByNum(TJS_MEMBERENSURE, 1, &h, array);
                    *result = tTJSVariant(array, array);
                    array->Release();
                }
            } catch(...) {
                // unhandled / missing storage: leave result void
            }
            return TJS_S_OK;
        }
    };

} // namespace

//---------------------------------------------------------------------------
// Attach members to the global Storages / Scripts / Layer native classes on
// link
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
            TJSNativeClassRegisterNCM(
                cls, TJS_W("saveOctet"), new tSaveOctetFunction(),
                cls->getClassName().c_str(), nitMethod, TJS_STATICMEMBER);
            TJSNativeClassRegisterNCM(
                cls, TJS_W("loadOctet"), new tLoadOctetFunction(),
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

    // Layer (alpha-movie frame helpers; original DLL provider, verified via
    // UTF-16 registration strings in the shipped PackinOne.dll).
    // NOTE: flags must be 0 (NOT TJS_STATICMEMBER): native-class members are
    // copied into each instance at creation only when non-static, and these
    // are called on Layer instances (targetLayer.fillAlpha() etc.)
    tTJSVariant layer;
    hr = global->PropGet(0, TJS_W("Layer"), nullptr, &layer, global);
    if(TJS_SUCCEEDED(hr)) {
        auto *cls = static_cast<tTJSNativeClass *>(layer.AsObjectNoAddRef());
        if(cls) {
            TJSNativeClassRegisterNCM(
                cls, TJS_W("fillAlpha"), new tFillAlphaFunction(),
                cls->getClassName().c_str(), nitMethod, 0);
            TJSNativeClassRegisterNCM(cls, TJS_W("copyBottomBlueToTopAlpha"),
                                      new tCopyBottomBlueToTopAlphaFunction(),
                                      cls->getClassName().c_str(), nitMethod,
                                      0);
            TJSNativeClassRegisterNCM(cls, TJS_W("copyRightBlueToLeftAlpha"),
                                      new tCopyRightBlueToLeftAlphaFunction(),
                                      cls->getClassName().c_str(), nitMethod,
                                      0);
            TJSNativeClassRegisterNCM(
                cls, TJS_W("clipAlphaRect"), new tClipAlphaRectFunction(),
                cls->getClassName().c_str(), nitMethod, 0);
        }
    }

    // System (fetchImageSize for pre-loading size probes)
    tTJSVariant system;
    hr = global->PropGet(0, TJS_W("System"), nullptr, &system, global);
    if(TJS_SUCCEEDED(hr)) {
        auto *cls = static_cast<tTJSNativeClass *>(system.AsObjectNoAddRef());
        if(cls) {
            TJSNativeClassRegisterNCM(
                cls, TJS_W("fetchImageSize"), new tFetchImageSizeFunction(),
                cls->getClassName().c_str(), nitMethod, TJS_STATICMEMBER);
        }
    }

    global->Release();
}
NCB_POST_REGIST_CALLBACK(PostRegistCallback);
