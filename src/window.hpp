#pragma once
#include "touchplay.hpp"

namespace tp {
// Owned by the message-loop thread; the session worker uses the synchronized API.
class PlayerWindow {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit PlayerWindow(const std::string& device);
    ~PlayerWindow();
    void media(const Media&);
    void status(const Json&);
    void report(const std::string&);
    void volume_report(const std::string&);
    void seek_enabled(bool);
    void seek_finished(const std::string&);
    std::optional<uint64_t> seek_action();
    bool cancelled() const;
    std::string action();
    void wait(unsigned ms);
    int run(const std::function<int()>& worker);
};
}
