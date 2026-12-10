#include "media/Video.h"
#include "core/Log.h"
#include "core/Util.h"

extern "C"
{
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libavutil/display.h>
    #include <libavutil/imgutils.h>
    #include <libavutil/opt.h>
    #include <libswresample/swresample.h>
    #include <libswscale/swscale.h>
}

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

namespace cg
{
    bool isVideoMime(const std::string &mime)
    {
        return startsWith(mime, "video/");
    }

    bool isVideoFile(const std::string &path)
    {
        static const std::vector<std::string> exts = {
            "mp4", "mov", "m4v", "webm", "mkv", "avi", "mpg", "mpeg", "mpe", "m2v",
            "m2ts", "mts", "ts", "m4p", "3gp", "3g2", "flv", "f4v", "vob", "wmv",
            "asf", "divx", "xvid", "ogv", "ogm", "mjpeg", "mjpg", "mjp",
        };
        std::string name = toLower(percentDecode(path));
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos)
        {
            name = name.substr(slash + 1);
        }
        const size_t query = name.find_first_of("?#");
        if (query != std::string::npos)
        {
            name = name.substr(0, query);
        }
        const std::string suffix = toLower(fileSuffix(name));
        return std::find(exts.begin(), exts.end(), suffix) != exts.end();
    }

    bool isImageFile(const std::string &path)
    {
        static const std::vector<std::string> exts = {"jpg", "jpeg", "png", "gif", "bmp", "tga", "webp"};
        return std::find(exts.begin(), exts.end(), toLower(fileSuffix(path))) != exts.end();
    }

    std::vector<std::string> listMediaFiles(const std::string &dir)
    {
        std::vector<std::string> out;
        std::error_code ec;
        for (const auto &e : std::filesystem::directory_iterator(u8path(dir), ec))
        {
            const std::string p = pathToUtf8(e.path());
            if (e.is_regular_file(ec) && (isImageFile(p) || isVideoFile(p)))
            {
                out.push_back(p);
            }
        }
        std::sort(out.begin(), out.end(), [](const std::string &a, const std::string &b) { return naturalCompare(fileName(a), fileName(b)) < 0; });
        return out;
    }

    namespace
    {
        constexpr int kAudioRate = 48000;
        constexpr int kAudioChannels = 2;

        std::string avError(int code)
        {
            char buf[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(code, buf, sizeof buf);
            return buf;
        }

        int streamRotation(const AVCodecParameters *par)
        {
            const AVPacketSideData *sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
            if (!sd || sd->size < 9 * sizeof(int32_t))
            {
                return 0;
            }
            const double theta = av_display_rotation_get(reinterpret_cast<const int32_t *>(sd->data));
            if (std::isnan(theta))
            {
                return 0;
            }
            int deg = int(std::lround(-theta / 90.0)) * 90;
            deg %= 360;
            return deg < 0 ? deg + 360 : deg;
        }

        double frameSeconds(const AVFrame *f, const AVStream *st)
        {
            int64_t ts = f->best_effort_timestamp;
            if (ts == AV_NOPTS_VALUE)
            {
                ts = f->pts;
            }
            if (ts == AV_NOPTS_VALUE)
            {
                return -1;
            }
            return double(ts) * av_q2d(st->time_base);
        }

        struct Picture
        {
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            double pts = 0;
            uint64_t serial = 0;
        };

        // converts a decoded frame to straight RGBA, applies the display rotation and scales it
        struct Scaler
        {
            SwsContext *sws = nullptr;
            int sw = 0, sh = 0, dw = 0, dh = 0;
            int format = -1;

            ~Scaler()
            {
                if (sws)
                {
                    sws_freeContext(sws);
                }
            }

            bool convert(const AVFrame *src, int rotation, int maxSide, Picture &out, std::string *error)
            {
                if (src->width <= 0 || src->height <= 0)
                {
                    if (error)
                    {
                        *error = "video frame has no pixels";
                    }
                    return false;
                }
                const bool turned = rotation == 90 || rotation == 270;
                const int dispW = turned ? src->height : src->width;
                const int dispH = turned ? src->width : src->height;
                double scale = 1;
                if (maxSide > 0)
                {
                    scale = std::min(1.0, double(maxSide) / double(std::max(dispW, dispH)));
                }
                const int outW = std::max(1, int(std::lround(dispW * scale)));
                const int outH = std::max(1, int(std::lround(dispH * scale)));
                // swscale cannot rotate: scale to the unrotated size, then turn the pixels
                const int preW = turned ? outH : outW;
                const int preH = turned ? outW : outH;
                if (!sws || sw != src->width || sh != src->height || dw != preW || dh != preH || format != int(src->format))
                {
                    if (sws)
                    {
                        sws_freeContext(sws);
                    }
                    sws = sws_getContext(src->width, src->height, AVPixelFormat(src->format), preW, preH, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (!sws)
                    {
                        if (error)
                        {
                            *error = "cannot convert the video picture";
                        }
                        return false;
                    }
                    sw = src->width;
                    sh = src->height;
                    dw = preW;
                    dh = preH;
                    format = int(src->format);
                }
                std::vector<uint8_t> pre(size_t(preW) * size_t(preH) * 4);
                uint8_t *dst[4] = {pre.data(), nullptr, nullptr, nullptr};
                int stride[4] = {preW * 4, 0, 0, 0};
                sws_scale(sws, src->data, src->linesize, 0, src->height, dst, stride);
                if (rotation == 0 || rotation == 360)
                {
                    out.rgba = std::move(pre);
                    out.w = outW;
                    out.h = outH;
                    return true;
                }
                out.rgba.resize(size_t(outW) * size_t(outH) * 4);
                out.w = outW;
                out.h = outH;
                for (int y = 0; y < outH; ++y)
                {
                    for (int x = 0; x < outW; ++x)
                    {
                        int sx = x, sy = y;
                        if (rotation == 90)
                        {
                            sx = y;
                            sy = preH - 1 - x;
                        }
                        else if (rotation == 180)
                        {
                            sx = preW - 1 - x;
                            sy = preH - 1 - y;
                        }
                        else if (rotation == 270)
                        {
                            sx = preW - 1 - y;
                            sy = x;
                        }
                        std::memcpy(&out.rgba[(size_t(y) * outW + x) * 4], &pre[(size_t(sy) * preW + sx) * 4], 4);
                    }
                }
                return true;
            }
        };

        // small synchronous reader used by probe/thumbnail code
        struct Reader
        {
            AVFormatContext *fmt = nullptr;
            AVCodecContext *video = nullptr;
            AVCodecContext *audio = nullptr;
            int vstream = -1, astream = -1;
            int rotation = 0;
            AVPacket *pkt = nullptr;
            AVFrame *frame = nullptr;
            Scaler scaler;

            ~Reader()
            {
                close();
            }

            void close()
            {
                av_frame_free(&frame);
                av_packet_free(&pkt);
                avcodec_free_context(&video);
                avcodec_free_context(&audio);
                if (fmt)
                {
                    avformat_close_input(&fmt);
                }
                vstream = astream = -1;
            }

            bool open(const std::string &path, bool needAudio, std::string *error)
            {
                int ret = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
                if (ret < 0)
                {
                    if (error)
                    {
                        *error = "cannot open the video: " + avError(ret);
                    }
                    return false;
                }
                ret = avformat_find_stream_info(fmt, nullptr);
                if (ret < 0)
                {
                    if (error)
                    {
                        *error = "cannot read the video: " + avError(ret);
                    }
                    return false;
                }
                vstream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
                if (vstream < 0)
                {
                    if (error)
                    {
                        *error = "the file contains no video";
                    }
                    return false;
                }
                if (!openCodec(vstream, &video, error))
                {
                    return false;
                }
                rotation = streamRotation(fmt->streams[vstream]->codecpar);
                if (needAudio)
                {
                    astream = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
                    if (astream >= 0 && !openCodec(astream, &audio, error))
                    {
                        return false;
                    }
                }
                pkt = av_packet_alloc();
                frame = av_frame_alloc();
                return pkt && frame;
            }

            bool openCodec(int index, AVCodecContext **out, std::string *error)
            {
                AVStream *st = fmt->streams[index];
                const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
                if (!codec)
                {
                    if (error)
                    {
                        *error = std::string("no decoder for ") + avcodec_get_name(st->codecpar->codec_id);
                    }
                    return false;
                }
                *out = avcodec_alloc_context3(codec);
                if (!*out || avcodec_parameters_to_context(*out, st->codecpar) < 0 || avcodec_open2(*out, codec, nullptr) < 0)
                {
                    if (error)
                    {
                        *error = std::string("cannot start the decoder for ") + codec->name;
                    }
                    return false;
                }
                return true;
            }

            // reads packets (audio is skipped) until a video frame is decoded at or after `seconds`
            bool readAt(double seconds, int maxSide, Picture &out, double *pts, std::string *error)
            {
                if (!seek(seconds) && seconds > 0.01)
                {
                    if (error)
                    {
                        *error = "cannot seek in the video";
                    }
                    return false;
                }
                const double target = std::max(0.0, seconds);
                while (true)
                {
                    int ret = av_read_frame(fmt, pkt);
                    if (ret < 0)
                    {
                        if (error)
                        {
                            *error = "no video frame at " + std::to_string(target) + " s";
                        }
                        return false;
                    }
                    if (pkt->stream_index == vstream)
                    {
                        ret = avcodec_send_packet(video, pkt);
                        av_packet_unref(pkt);
                        if (ret < 0 && ret != AVERROR(EAGAIN))
                        {
                            continue;
                        }
                        while (avcodec_receive_frame(video, frame) == 0)
                        {
                            const double t = frameSeconds(frame, fmt->streams[vstream]);
                            if (t < 0 || t + 0.001 >= target)
                            {
                                if (!scaler.convert(frame, rotation, maxSide, out, error))
                                {
                                    av_frame_unref(frame);
                                    return false;
                                }
                                out.pts = t;
                                if (pts)
                                {
                                    *pts = t;
                                }
                                av_frame_unref(frame);
                                return true;
                            }
                            av_frame_unref(frame);
                        }
                    }
                    else
                    {
                        av_packet_unref(pkt);
                    }
                }
            }

            bool seek(double seconds)
            {
                const int64_t ts = int64_t(std::max(0.0, seconds) * AV_TIME_BASE);
                if (av_seek_frame(fmt, -1, ts, AVSEEK_FLAG_BACKWARD) < 0)
                {
                    return false;
                }
                avcodec_flush_buffers(video);
                if (audio)
                {
                    avcodec_flush_buffers(audio);
                }
                return true;
            }
        };
    }

    VideoInfo probeVideo(const std::string &path)
    {
        av_log_set_level(AV_LOG_ERROR);
        VideoInfo info;
        info.sizeBytes = std::max<int64_t>(0, fileSize(path));
        AVFormatContext *fmt = nullptr;
        int ret = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
        if (ret < 0)
        {
            info.error = "cannot open the video: " + avError(ret);
            return info;
        }
        ret = avformat_find_stream_info(fmt, nullptr);
        if (ret < 0)
        {
            info.error = "cannot read the video: " + avError(ret);
            avformat_close_input(&fmt);
            return info;
        }
        const int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vi < 0)
        {
            info.error = "the file contains no video";
            avformat_close_input(&fmt);
            return info;
        }
        const AVStream *vs = fmt->streams[vi];
        const AVCodecParameters *vp = vs->codecpar;
        info.videoCodec = avcodec_get_name(vp->codec_id);
        info.frameRate = av_q2d(av_guess_frame_rate(fmt, fmt->streams[vi], nullptr));
        const int rot = streamRotation(vp);
        info.rotationDegrees = rot;
        const bool turned = rot == 90 || rot == 270;
        info.width = turned ? vp->height : vp->width;
        info.height = turned ? vp->width : vp->height;
        if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        {
            info.durationSeconds = double(fmt->duration) / AV_TIME_BASE;
        }
        else if (vs->duration != AV_NOPTS_VALUE && vs->duration > 0)
        {
            info.durationSeconds = double(vs->duration) * av_q2d(vs->time_base);
        }
        const int ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (ai >= 0)
        {
            const AVCodecParameters *ap = fmt->streams[ai]->codecpar;
            info.audioCodec = avcodec_get_name(ap->codec_id);
            info.sampleRate = ap->sample_rate;
            info.channels = ap->ch_layout.nb_channels;
        }
        info.ok = info.width > 0 && info.height > 0;
        if (!info.ok && info.error.empty())
        {
            info.error = "the video has no picture";
        }
        avformat_close_input(&fmt);
        return info;
    }

    bool videoFrameAt(const std::string &path, double seconds, int maxSide, Bitmap &out, std::string *error)
    {
        Reader r;
        std::string why;
        if (!r.open(path, false, &why))
        {
            if (error)
            {
                *error = why;
            }
            return false;
        }
        Picture pic;
        if (!r.readAt(seconds, maxSide, pic, nullptr, &why))
        {
            if (error)
            {
                *error = why;
            }
            return false;
        }
        out.w = pic.w;
        out.h = pic.h;
        out.rgba = std::move(pic.rgba);
        return out.valid();
    }

    struct VideoPlayer::Impl
    {
        VideoInfo info;
        AVFormatContext *fmt = nullptr;
        AVCodecContext *video = nullptr;
        AVCodecContext *audio = nullptr;
        AVStream *vstream = nullptr;
        AVStream *astream = nullptr;
        AVPacket *pkt = nullptr;
        AVFrame *vframe = nullptr;
        AVFrame *aframe = nullptr;
        int rotation = 0;
        Scaler scaler;
        SwrContext *swr = nullptr;
        int swrFormat = -1, swrRate = 0, swrChannels = 0;
        SDL_AudioStream *device = nullptr;
        std::thread worker;
        std::atomic<bool> stop{false};
        std::atomic<bool> playing{false};
        std::atomic<int64_t> seekUs{-1};
        // playback clock: base position and the moment it was taken, always read and written together
        mutable std::mutex clockMu;
        double clockBase = 0;
        uint64_t clockStartNs = 0;
        bool audioSubsystem = false; // SDL audio was initialised by this player and is released in close()
        std::shared_ptr<MediaSource> source; // streaming instead of a local file
        AVIOContext *avio = nullptr;
        int64_t ioPos = 0;

        static int ioRead(void *opaque, uint8_t *buf, int size)
        {
            auto *self = static_cast<Impl *>(opaque);
            const int n = self->source->read(self->ioPos, buf, size);
            if (n <= 0)
            {
                return n == 0 ? AVERROR_EOF : AVERROR(EIO);
            }
            self->ioPos += n;
            return n;
        }

        static int64_t ioSeek(void *opaque, int64_t offset, int whence)
        {
            auto *self = static_cast<Impl *>(opaque);
            const int64_t size = self->source->size();
            if (whence & AVSEEK_SIZE)
            {
                return size;
            }
            switch (whence & ~AVSEEK_FORCE)
            {
                case SEEK_SET: self->ioPos = offset; break;
                case SEEK_CUR: self->ioPos += offset; break;
                case SEEK_END: self->ioPos = size + offset; break;
                default: return -1;
            }
            self->ioPos = std::clamp<int64_t>(self->ioPos, 0, size);
            return self->ioPos;
        }

        void setClock(double base)
        {
            std::lock_guard<std::mutex> l(clockMu);
            clockBase = base;
            clockStartNs = SDL_GetTicksNS();
        }

        std::pair<double, uint64_t> clock() const
        {
            std::lock_guard<std::mutex> l(clockMu);
            return {clockBase, clockStartNs};
        }
        std::atomic<float> volume{1.f};
        std::atomic<bool> eof{false};
        std::mutex frameMu;
        std::deque<Picture> queue;
        size_t maxQueue = 6;
        uint64_t nextSerial = 1;
        uint64_t lastSerial = 0;
        std::mutex audioMu;
        std::deque<uint8_t> audioBytes;

        ~Impl()
        {
            close();
        }

        void close()
        {
            stop = true;
            if (source)
            {
                source->cancel(); // a network read must not hold up the join
            }
            if (worker.joinable())
            {
                worker.join();
            }
            if (device)
            {
                SDL_PauseAudioStreamDevice(device);
                SDL_DestroyAudioStream(device);
                device = nullptr;
            }
            if (audioSubsystem)
            {
                SDL_QuitSubSystem(SDL_INIT_AUDIO); // balances the init of this player
                audioSubsystem = false;
            }
            swr_free(&swr);
            av_frame_free(&vframe);
            av_frame_free(&aframe);
            av_packet_free(&pkt);
            avcodec_free_context(&video);
            avcodec_free_context(&audio);
            if (fmt)
            {
                avformat_close_input(&fmt);
            }
            if (avio) // custom I/O is not closed with the format context
            {
                av_freep(&avio->buffer);
                avio_context_free(&avio);
            }
            source.reset();
            ioPos = 0;
            vstream = astream = nullptr;
            std::lock_guard<std::mutex> l(frameMu);
            queue.clear();
            std::lock_guard<std::mutex> a(audioMu);
            audioBytes.clear();
        }

        bool open(const std::string &path, std::string *error)
        {
            stop = false;
            eof = false;
            playing = false;
            seekUs = -1;
            setClock(0);
            lastSerial = 0;
            nextSerial = 1;
            info = VideoInfo{};
            av_log_set_level(AV_LOG_ERROR);
            int ret = 0;
            if (source)
            {
                constexpr int kIoBuffer = 256 * 1024;
                auto *buffer = static_cast<uint8_t *>(av_malloc(kIoBuffer));
                avio = buffer ? avio_alloc_context(buffer, kIoBuffer, 0, this, &Impl::ioRead, nullptr, &Impl::ioSeek) : nullptr;
                fmt = avio ? avformat_alloc_context() : nullptr;
                if (!avio || !fmt)
                {
                    if (!avio)
                    {
                        av_free(buffer);
                    }
                    if (error)
                    {
                        *error = "out of memory";
                    }
                    return false;
                }
                fmt->pb = avio;
                fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
                ret = avformat_open_input(&fmt, nullptr, nullptr, nullptr);
            }
            else
            {
                ret = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
            }
            if (ret < 0)
            {
                if (error)
                {
                    *error = "cannot open the video: " + avError(ret);
                }
                return false;
            }
            ret = avformat_find_stream_info(fmt, nullptr);
            if (ret < 0)
            {
                if (error)
                {
                    *error = "cannot read the video: " + avError(ret);
                }
                return false;
            }
            const int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (vi < 0)
            {
                if (error)
                {
                    *error = "the file contains no video";
                }
                return false;
            }
            vstream = fmt->streams[vi];
            if (!openCodec(vi, &video, error))
            {
                return false;
            }
            rotation = streamRotation(vstream->codecpar);
            const bool turned = rotation == 90 || rotation == 270;
            info.width = turned ? video->height : video->width;
            info.height = turned ? video->width : video->height;
            info.rotationDegrees = rotation;
            info.videoCodec = avcodec_get_name(video->codec_id);
            info.sizeBytes = source ? source->size() : fileSize(path);
            info.frameRate = av_q2d(av_guess_frame_rate(fmt, vstream, nullptr));
            if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
            {
                info.durationSeconds = double(fmt->duration) / AV_TIME_BASE;
            }
            else if (vstream->duration != AV_NOPTS_VALUE && vstream->duration > 0)
            {
                info.durationSeconds = double(vstream->duration) * av_q2d(vstream->time_base);
            }
            info.ok = info.width > 0 && info.height > 0;
            if (!info.ok)
            {
                if (error)
                {
                    *error = "the video has no picture";
                }
                return false;
            }

            const int ai = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
            if (ai >= 0)
            {
                astream = fmt->streams[ai];
                if (openCodec(ai, &audio, nullptr))
                {
                    info.audioCodec = avcodec_get_name(audio->codec_id);
                    info.sampleRate = audio->sample_rate;
                    info.channels = audio->ch_layout.nb_channels;
                }
                else
                {
                    audio = nullptr;
                    astream = nullptr;
                }
            }
            pkt = av_packet_alloc();
            vframe = av_frame_alloc();
            aframe = av_frame_alloc();
            if (!pkt || !vframe || !aframe)
            {
                if (error)
                {
                    *error = "out of memory";
                }
                return false;
            }
            if (info.hasAudio())
            {
                openAudio();
                if (!device)
                {
                    log::warn("video", "no audio output device; playing without sound");
                }
            }
            const size_t frameBytes = size_t(std::max(1, info.width)) * size_t(std::max(1, info.height)) * 4;
            maxQueue = std::clamp<size_t>(size_t(64) * 1024 * 1024 / std::max<size_t>(1, frameBytes), 2, 8);
            worker = std::thread([this]
            {
                run();
            });
            return true;
        }

        bool openCodec(int index, AVCodecContext **out, std::string *error)
        {
            AVStream *st = fmt->streams[index];
            const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!codec)
            {
                if (error)
                {
                    *error = std::string("no decoder for ") + avcodec_get_name(st->codecpar->codec_id);
                }
                return false;
            }
            *out = avcodec_alloc_context3(codec);
            if (!*out || avcodec_parameters_to_context(*out, st->codecpar) < 0 || avcodec_open2(*out, codec, nullptr) < 0)
            {
                if (error)
                {
                    *error = std::string("cannot start the decoder for ") + codec->name;
                }
                return false;
            }
            return true;
        }

        void openAudio()
        {
            if (!audioSubsystem)
            {
                if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
                {
                    log::warn("video", std::string("cannot start SDL audio: ") + SDL_GetError());
                    return;
                }
                audioSubsystem = true;
            }
            SDL_AudioSpec spec{};
            spec.format = SDL_AUDIO_S16;
            spec.channels = kAudioChannels;
            spec.freq = kAudioRate;
            device = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &Impl::audioCallback, this);
            if (!device)
            {
                log::warn("video", std::string("cannot open the audio device: ") + SDL_GetError());
            }
        }

        static void SDLCALL audioCallback(void *userdata, SDL_AudioStream *stream, int additional, int)
        {
            auto *self = static_cast<Impl *>(userdata);
            if (additional <= 0)
            {
                return;
            }
            std::vector<uint8_t> out(size_t(additional), 0);
            size_t copied = 0;
            {
                std::lock_guard<std::mutex> l(self->audioMu);
                copied = std::min<size_t>(size_t(additional), self->audioBytes.size());
                for (size_t i = 0; i < copied; ++i)
                {
                    out[i] = self->audioBytes.front();
                    self->audioBytes.pop_front();
                }
            }
            const float volume = self->volume.load();
            if (volume != 1.f && copied >= 2)
            {
                int16_t *samples = reinterpret_cast<int16_t *>(out.data());
                const size_t n = copied / 2;
                for (size_t i = 0; i < n; ++i)
                {
                    samples[i] = int16_t(std::lround(float(samples[i]) * volume));
                }
            }
            SDL_PutAudioStreamData(stream, out.data(), additional);
        }

        bool tooFarAhead()
        {
            if (!playing.load())
            {
                std::lock_guard<std::mutex> l(frameMu);
                if (!queue.empty())
                {
                    return true; // while paused one picture is enough
                }
            }
            {
                std::lock_guard<std::mutex> l(frameMu);
                if (queue.size() >= maxQueue)
                {
                    return true;
                }
            }
            if (device)
            {
                std::lock_guard<std::mutex> l(audioMu);
                if (audioBytes.size() >= size_t(kAudioRate) * kAudioChannels * 2 * 2) // two seconds
                {
                    return true;
                }
            }
            return false;
        }

        void run()
        {
            while (!stop.load())
            {
                const int64_t seek = seekUs.exchange(-1);
                if (seek >= 0)
                {
                    doSeek(double(seek) / 1e6);
                    continue;
                }
                if (eof.load() || tooFarAhead())
                {
                    SDL_Delay(8);
                    continue;
                }
                int ret = av_read_frame(fmt, pkt);
                if (ret < 0)
                {
                    if (ret != AVERROR_EOF)
                    {
                        log::warn("video", "read error: " + avError(ret));
                    }
                    flush();
                    eof = true;
                    continue;
                }
                if (pkt->stream_index == vstream->index)
                {
                    decodeVideo(pkt);
                }
                else if (astream && pkt->stream_index == astream->index && device)
                {
                    decodeAudio(pkt);
                }
                av_packet_unref(pkt);
            }
        }

        void drainVideo()
        {
            while (avcodec_receive_frame(video, vframe) == 0)
            {
                Picture pic;
                if (scaler.convert(vframe, rotation, 0, pic, nullptr))
                {
                    pic.pts = frameSeconds(vframe, vstream);
                    std::lock_guard<std::mutex> l(frameMu);
                    pic.serial = nextSerial++;
                    queue.push_back(std::move(pic));
                    while (queue.size() > maxQueue + 2)
                    {
                        queue.pop_front();
                    }
                }
                av_frame_unref(vframe);
            }
        }

        void decodeVideo(AVPacket *packet)
        {
            int ret = avcodec_send_packet(video, packet);
            if (ret == AVERROR(EAGAIN))
            {
                drainVideo();
                ret = avcodec_send_packet(video, packet);
            }
            if (ret < 0 && ret != AVERROR_EOF)
            {
                return;
            }
            drainVideo();
        }

        void drainAudio()
        {
            while (avcodec_receive_frame(audio, aframe) == 0)
            {
                encodeAudio(aframe);
                av_frame_unref(aframe);
            }
        }

        void decodeAudio(AVPacket *packet)
        {
            if (!audio)
            {
                return;
            }
            int ret = avcodec_send_packet(audio, packet);
            if (ret == AVERROR(EAGAIN))
            {
                drainAudio();
                ret = avcodec_send_packet(audio, packet);
            }
            if (ret < 0 && ret != AVERROR_EOF)
            {
                return;
            }
            drainAudio();
        }

        void encodeAudio(const AVFrame *f)
        {
            const AVChannelLayout *in = &f->ch_layout;
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            if (in->nb_channels <= 0)
            {
                in = &stereo;
            }
            if (!swr || swrFormat != int(f->format) || swrRate != f->sample_rate || swrChannels != in->nb_channels)
            {
                swr_free(&swr);
                AVChannelLayout out = AV_CHANNEL_LAYOUT_STEREO;
                if (swr_alloc_set_opts2(&swr, &out, AV_SAMPLE_FMT_S16, kAudioRate, in, AVSampleFormat(f->format), f->sample_rate, 0, nullptr) < 0 || !swr || swr_init(swr) < 0)
                {
                    swr_free(&swr);
                    return;
                }
                swrFormat = int(f->format);
                swrRate = f->sample_rate;
                swrChannels = in->nb_channels;
            }
            const int dstSamples = int(av_rescale_rnd(swr_get_delay(swr, f->sample_rate) + f->nb_samples, kAudioRate, f->sample_rate, AV_ROUND_UP));
            if (dstSamples <= 0)
            {
                return;
            }
            std::vector<uint8_t> buf(size_t(dstSamples) * kAudioChannels * 2);
            uint8_t *dst[1] = {buf.data()};
            const int got = swr_convert(swr, dst, dstSamples, const_cast<const uint8_t **>(f->extended_data), f->nb_samples);
            if (got <= 0)
            {
                return;
            }
            buf.resize(size_t(got) * kAudioChannels * 2);
            std::lock_guard<std::mutex> l(audioMu);
            audioBytes.insert(audioBytes.end(), buf.begin(), buf.end());
        }

        void flush()
        {
            if (avcodec_send_packet(video, nullptr) == AVERROR(EAGAIN))
            {
                drainVideo();
                avcodec_send_packet(video, nullptr);
            }
            drainVideo();
            if (audio && device)
            {
                if (avcodec_send_packet(audio, nullptr) == AVERROR(EAGAIN))
                {
                    drainAudio();
                    avcodec_send_packet(audio, nullptr);
                }
                drainAudio();
            }
        }

        void doSeek(double seconds)
        {
            const int64_t ts = int64_t(std::max(0.0, seconds) * AV_TIME_BASE);
            const int ret = av_seek_frame(fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
            if (ret < 0)
            {
                log::warn("video", "cannot seek: " + avError(ret));
            }
            avcodec_flush_buffers(video);
            if (audio)
            {
                avcodec_flush_buffers(audio);
            }
            swr_free(&swr);
            swrFormat = -1;
            swrRate = 0;
            swrChannels = 0;
            {
                std::lock_guard<std::mutex> l(frameMu);
                queue.clear();
            }
            {
                std::lock_guard<std::mutex> l(audioMu);
                audioBytes.clear();
            }
            if (device)
            {
                SDL_ClearAudioStream(device);
            }
            eof = false;
            setClock(seconds);
        }
    };

    VideoPlayer::VideoPlayer(): m(std::make_unique<Impl>()) {}
    VideoPlayer::~VideoPlayer() = default;

    bool VideoPlayer::open(const std::string &path, std::string *error)
    {
        m->close();
        if (!m->open(path, error))
        {
            close();
            return false;
        }
        return true;
    }

    bool VideoPlayer::openSource(std::shared_ptr<MediaSource> source, std::string *error)
    {
        m->close();
        m->source = std::move(source);
        if (!m->open({}, error))
        {
            close();
            return false;
        }
        return true;
    }

    void VideoPlayer::close()
    {
        m->close();
        m->info = VideoInfo{};
    }

    bool VideoPlayer::isOpen() const
    {
        return m->fmt != nullptr && m->worker.joinable();
    }

    const VideoInfo &VideoPlayer::info() const
    {
        return m->info;
    }

    void VideoPlayer::play()
    {
        if (!isOpen())
        {
            return;
        }
        if (m->eof.load() && m->info.durationSeconds > 0 && position() >= m->info.durationSeconds - 0.05)
        {
            seek(0);
        }
        m->setClock(position());
        m->playing = true;
        if (m->device)
        {
            SDL_ResumeAudioStreamDevice(m->device);
        }
    }

    void VideoPlayer::pause()
    {
        if (!isOpen())
        {
            return;
        }
        m->setClock(position());
        m->playing = false;
        if (m->device)
        {
            SDL_PauseAudioStreamDevice(m->device);
        }
    }

    bool VideoPlayer::playing() const
    {
        return m->playing.load();
    }

    void VideoPlayer::toggle()
    {
        if (playing())
        {
            pause();
        }
        else
        {
            play();
        }
    }

    void VideoPlayer::seek(double seconds)
    {
        if (!isOpen())
        {
            return;
        }
        seconds = std::max(0.0, seconds);
        if (m->info.durationSeconds > 0)
        {
            seconds = std::min(seconds, m->info.durationSeconds);
        }
        m->setClock(seconds);
        m->seekUs = int64_t(seconds * 1e6);
    }

    double VideoPlayer::position() const
    {
        const auto [base, startNs] = m->clock();
        if (!m->playing.load())
        {
            return base;
        }
        double p = base + double(SDL_GetTicksNS() - startNs) / 1e9;
        if (m->info.durationSeconds > 0)
        {
            p = std::min(p, m->info.durationSeconds);
        }
        return p;
    }

    double VideoPlayer::duration() const
    {
        return m->info.durationSeconds;
    }

    bool VideoPlayer::finished() const
    {
        if (!isOpen() || !m->eof.load())
        {
            return false;
        }
        return m->info.durationSeconds <= 0 || position() >= m->info.durationSeconds - 0.05;
    }

    void VideoPlayer::setVolume(float volume)
    {
        m->volume = std::clamp(volume, 0.f, 1.f);
    }

    float VideoPlayer::volume() const
    {
        return m->volume.load();
    }

    bool VideoPlayer::frame(std::vector<uint8_t> &rgba, int &w, int &h, uint64_t &serial)
    {
        if (!isOpen())
        {
            return false;
        }
        const double pos = position();
        std::lock_guard<std::mutex> l(m->frameMu);
        if (m->queue.empty())
        {
            return false;
        }
        size_t take = 0;
        while (take + 1 < m->queue.size() && m->queue[take + 1].pts >= 0 && m->queue[take + 1].pts <= pos + 0.002)
        {
            ++take;
        }
        if (take > 0)
        {
            m->queue.erase(m->queue.begin(), m->queue.begin() + std::ptrdiff_t(take));
        }
        const Picture &pic = m->queue.front();
        if (pic.serial == m->lastSerial)
        {
            return false;
        }
        m->lastSerial = pic.serial;
        rgba = pic.rgba;
        w = pic.w;
        h = pic.h;
        serial = pic.serial;
        return true;
    }
}
