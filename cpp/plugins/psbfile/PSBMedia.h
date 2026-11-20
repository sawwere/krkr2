//
// Created by LiDon on 2025/9/11.
//
#pragma once

#include "PSBValue.h"
#include "StorageIntf.h"

#include <functional>
#include <set>

namespace PSB {
    class PSBMedia : public iTVPStorageMedia {
    public:
        PSBMedia() { _ref = 1; }

        ~PSBMedia() override = default;

        void AddRef() override { _ref++; }

        void Release() override {
            if(_ref == 1)
                delete this;
            else
                _ref--;
        }

        void GetName(ttstr &name) override { name = TJS_W("psb"); }

        void NormalizeDomainName(ttstr &name) override;

        void NormalizePathName(ttstr &name) override;

        bool CheckExistentStorage(const ttstr &name) override;

        tTJSBinaryStream *Open(const ttstr &name, tjs_uint32 flags) override;

        void GetListAt(const ttstr &name, iTVPStorageLister *lister) override;

        void GetLocallyAccessibleName(ttstr &name) override;

        void add(const std::string &name,
                 const std::shared_ptr<PSBResource> &resource);

        // Set a callback that parses a not-yet-loaded container (used for
        // lazy registration on the first psb:// lookup miss).
        void setLazyLoader(std::function<bool(const ttstr &)> loader) {
            _lazyLoader = std::move(loader);
        }

    private:
        // look up `name`, and on a miss parse the container named by the
        // first path component once, then retry
        bool ensureResource(const ttstr &name);

        int _ref = 0;
        std::unordered_map<std::string, PSBResource> _resources;
        std::function<bool(const ttstr &)> _lazyLoader;
        std::set<std::string> _lazyLoadedContainers;
    };
} // namespace PSB