#pragma once

#include "core/Types.h"
#include <atomic>
#include <string>
#include <vector>

namespace cg
{
    class HostProvider
    {
        public:
            virtual ~HostProvider() = default;
            virtual std::string id() const = 0; // "pixhost", "imgbox", "imagebam", "catbox"
            virtual std::string displayName() const = 0;
            virtual bool supportsGalleries() const = 0;
            virtual int64_t maxFileSize() const = 0;
            virtual std::vector<std::string> acceptedExtensions() const = 0;
            virtual int maxParallelUploadsPerGallery() const { return 2; }
            virtual int maxParallelUploadsPerHost() const { return 2; }
            virtual bool storesPhotos() const { return true; } // false: video parts only (Catbox)
            void setRating(ContentRating r) { m_adult = r == ContentRating::Adult; }
            bool adult() const { return m_adult; }
            virtual RemoteGallery createGallery(const std::string &title) = 0;
            virtual UploadedImage upload(const std::string &localPath, const RemoteGallery *gallery, ProgressFn progress) = 0;
            virtual RemoteGallery refreshGallery(const RemoteGallery &g) { return g; }

        protected:
            void checkLocalFile(const std::string &path) const;

        private:
            std::atomic<bool> m_adult{false};
    };
}
