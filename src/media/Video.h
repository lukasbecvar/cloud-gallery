#pragma once

#include "media/Image.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace cg
{
    struct VideoInfo
    {
        bool ok = false;
        std::string error;
        int width = 0, height = 0;
        double durationSeconds = 0;
        double frameRate = 0;
        std::string videoCodec;
        std::string audioCodec;
        int sampleRate = 0;
        int channels = 0;
        int64_t sizeBytes = 0;
        int rotationDegrees = 0;
        bool hasAudio() const { return !audioCodec.empty() && channels > 0; }
    };

    bool isVideoMime(const std::string &mime);
    bool isVideoFile(const std::string &path);
    bool isImageFile(const std::string &path);
    std::vector<std::string> listMediaFiles(const std::string &dir); // images and videos directly in dir, natural name order
    VideoInfo probeVideo(const std::string &path);
    bool videoFrameAt(const std::string &path, double seconds, int maxSide, Bitmap &out, std::string *error = nullptr);

    // random-access bytes of a video that is not a local file (e.g. its parts on Catbox); read() is called from the player's thread
    class MediaSource
    {
        public:
            virtual ~MediaSource() = default;
            virtual int64_t size() const = 0;
            virtual int read(int64_t offset, uint8_t *buf, int size) = 0; // bytes read, 0 at the end, -1 on error
            virtual void cancel() {} // unblock a read in progress: the player is closing
            virtual bool prebuffer(int blocks, int timeoutMs) { (void)blocks; (void)timeoutMs; return true; } // wait until data ahead of the read position is ready
    };

    class VideoPlayer
    {
        public:
            VideoPlayer();
            ~VideoPlayer();
            VideoPlayer(const VideoPlayer &) = delete;
            VideoPlayer &operator=(const VideoPlayer &) = delete;
            bool open(const std::string &path, std::string *error);
            bool openSource(std::shared_ptr<MediaSource> source, std::string *error); // streams instead of reading a file
            void close();
            bool isOpen() const;
            const VideoInfo &info() const;
            void play();
            void pause();
            bool playing() const;
            void toggle();
            void seek(double seconds);
            double position() const;
            double duration() const;
            bool finished() const;
            void setVolume(float volume);
            float volume() const;
            bool frame(std::vector<uint8_t> &rgba, int &w, int &h, uint64_t &serial);

        private:
            struct Impl;
            std::unique_ptr<Impl> m;
    };
}
