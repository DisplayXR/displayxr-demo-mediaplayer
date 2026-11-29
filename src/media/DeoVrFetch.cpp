// SPDX-License-Identifier: Apache-2.0
#include "media/DeoVrFetch.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "media/StreamUrl.h"

#if MEDIAPLAYER_WITH_FFMPEG
extern "C" {
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}
#endif

namespace mp::deovr {

namespace {
constexpr size_t kMaxBytes = 16u << 20;  // a library of thousands of entries is a few MB
}

std::shared_ptr<FetchJob> FetchJob::Start(const std::string& source, const std::string& url, int timeoutMs) {
    auto job = std::shared_ptr<FetchJob>(new FetchJob());
    job->source_ = source;
    job->url_ = url;
    std::thread([job, timeoutMs] { job->Run(timeoutMs); }).detach();
    return job;
}

bool FetchJob::Done(std::string& text, std::string& error) const {
    std::lock_guard<std::mutex> lk(m_);
    if (!done_) return false;
    text = text_;
    error = error_;
    return true;
}

void FetchJob::Run(int timeoutMs) {
    std::string text, err;
    if (!stream::IsNetworkUrl(url_)) {
        std::ifstream in(std::filesystem::u8path(url_), std::ios::binary);
        if (!in) {
            err = "Could not open the DeoVR library file";
        } else {
            std::ostringstream ss;
            ss << in.rdbuf();
            text = ss.str();
            if (text.size() > kMaxBytes) err = "The DeoVR library is too large", text.clear();
        }
    } else {
#if MEDIAPLAYER_WITH_FFMPEG
        AVDictionary* opts = nullptr;
        av_dict_set_int(&opts, "rw_timeout", (int64_t)timeoutMs * 1000, 0);
        av_dict_set_int(&opts, "timeout", (int64_t)timeoutMs * 1000, 0);
        // A neutral client name: no user or machine details leave the player.
        av_dict_set(&opts, "user_agent", "DisplayXR-MediaPlayer", 0);
        AVIOContext* io = nullptr;
        const int rc = avio_open2(&io, url_.c_str(), AVIO_FLAG_READ, nullptr, &opts);
        av_dict_free(&opts);
        if (rc < 0 || !io) {
            char buf[128] = {};
            av_strerror(rc, buf, sizeof(buf));
            err = std::string("Could not reach the DeoVR library (") + buf + ")";
        } else {
            unsigned char chunk[16384];
            for (;;) {
                const int n = avio_read(io, chunk, (int)sizeof(chunk));
                if (n <= 0) break;
                text.append((const char*)chunk, (size_t)n);
                if (text.size() > kMaxBytes) {
                    err = "The DeoVR library is too large";
                    text.clear();
                    break;
                }
            }
            avio_closep(&io);
            if (text.empty() && err.empty()) err = "The DeoVR library was empty";
        }
#else
        err = "DeoVR links need a build with FFmpeg";
#endif
    }
    std::lock_guard<std::mutex> lk(m_);
    text_ = std::move(text);
    error_ = std::move(err);
    done_ = true;
}

}  // namespace mp::deovr
