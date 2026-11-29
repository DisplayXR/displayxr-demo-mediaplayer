// SPDX-License-Identifier: Apache-2.0
//
// DeoVrFetch: read a DeoVR library's JSON (media/DeoVr) off the render thread. A URL goes
// through the bundled FFmpeg's http / https protocols (the ones stream URLs already use, so
// no new dependency); anything else is read as a local file. One job per open; a newer open
// simply ignores an older job's result (the job owns its own state).
#pragma once

#include <memory>
#include <mutex>
#include <string>

namespace mp::deovr {

class FetchJob {
public:
    // Starts reading `url` on a detached thread. `timeoutMs` bounds each network read.
    static std::shared_ptr<FetchJob> Start(const std::string& source, const std::string& url, int timeoutMs = 8000);

    // True once the read finished; `text` / `error` are then final.
    bool Done(std::string& text, std::string& error) const;
    const std::string& Source() const { return source_; }  // what the user opened
    const std::string& Url() const { return url_; }        // what was fetched (the base URL)

private:
    void Run(int timeoutMs);
    std::string source_, url_;
    mutable std::mutex m_;
    bool done_ = false;
    std::string text_, error_;
};

}  // namespace mp::deovr
