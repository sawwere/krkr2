//
// Created by LiDon on 2025/9/11.
//

#include "PSBMedia.h"

#include "StorageIntf.h"
#include "UtilStreams.h"
#include "MsgIntf.h"

#include "log/TVPLog.h"

namespace PSB {
    void PSBMedia::NormalizeDomainName(ttstr &name) {
        // Games build psb:// URLs from the storage BASENAME, lower-cased
        // (psdlayer.tjs: "psb://" + extractStorageName(storage).toLowerCase()
        // + "/" + id + ".tlg"). The container name here may arrive as a full
        // engine path or archive URL ("file://...data.xp3>uipsd/Message.PIMG"),
        // so reduce it to the basename first — the old first-dot lowercase
        // mangled full paths ("file://.users/...") and every lookup missed.
        name = TVPExtractStorageName(name);
        name.ToLowerCase();
    }

    void PSBMedia::NormalizePathName(ttstr &name) {
        // province(_p), mask(_m)
    }

    bool PSBMedia::ensureResource(const ttstr &name) {
        if(_resources.find(name.AsStdString()) != _resources.end())
            return true;
        if(!_lazyLoader)
            return false;
        // the URL's first path component names the container
        // ("psb://message.pimg/5576.tlg" -> "message.pimg"); parse it once
        ttstr container = name;
        tjs_int slash = container.IndexOf(TJS_W('/'));
        if(slash < 0)
            return false;
        container = container.SubString(0, slash);
        std::string key = container.AsStdString();
        if(_lazyLoadedContainers.count(key))
            return false; // already tried and missed
        _lazyLoadedContainers.insert(key);
        return _lazyLoader(container);
    }

    bool PSBMedia::CheckExistentStorage(const ttstr &name) {
        if(_resources.find(name.AsStdString()) != _resources.end())
            return true;
        ensureResource(name);
        return _resources.find(name.AsStdString()) != _resources.end();
    }

    tTJSBinaryStream *PSBMedia::Open(const ttstr &name, tjs_uint32 flags) {
        auto found = _resources.find(name.AsStdString());
        if((flags & TJS_BS_ACCESS_MASK) != TJS_BS_READ ||
           found == _resources.end()) {
            ensureResource(name);
            found = _resources.find(name.AsStdString());
        }
        if((flags & TJS_BS_ACCESS_MASK) != TJS_BS_READ ||
           found == _resources.end())
            TVPThrowExceptionMessage(TVPCannotOpenStorage, name);
        auto memoryStream = std::make_unique<tTVPMemoryStream>();
        const auto &res = found->second;
        memoryStream->WriteBuffer(res.data.data(), res.data.size());
        memoryStream->Seek(0, TJS_BS_SEEK_SET);
        return memoryStream.release();
    }

    void PSBMedia::GetListAt(const ttstr &name, iTVPStorageLister *lister) {
        std::string prefix = name.AsStdString();
        if(!prefix.empty() && prefix.back() != '/')
            prefix += '/';
        for(const auto &[key, resource] : _resources) {
            if(key.compare(0, prefix.size(), prefix) != 0)
                continue;
            const auto leaf = key.substr(prefix.size());
            if(!leaf.empty() && leaf.find('/') == std::string::npos)
                lister->Add(ttstr{ leaf });
        }
    }

    void PSBMedia::GetLocallyAccessibleName(ttstr &name) {
        G_PluginLog.error("can't get GetLocallyAccessibleName from {}!",
                          name.AsStdString());
    }

    void PSBMedia::add(const std::string &name,
                       const std::shared_ptr<PSBResource> &resource) {
        this->_resources[name] = *resource;
    }
} // namespace PSB
