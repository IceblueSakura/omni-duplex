#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace omni::staged {

// One process, one owner-thread reader/writer. stdout is also used by C code
// inside the inference engine: redirect the descriptor, not just std::cout.
class SessionWire {
public:
    explicit SessionWire(std::string id) : id_(std::move(id)) {
        if (id_.empty() || id_.size() > 64 || id_.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
            throw std::invalid_argument("invalid session id");
        fd_ = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        if (fd_ < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) throw std::runtime_error("cannot reserve session event pipe");
        const int flags = fcntl(STDIN_FILENO, F_GETFL);
        if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0)
            throw std::runtime_error("cannot configure command pipe");
    }
    ~SessionWire() { close(fd_); }
    SessionWire(const SessionWire&) = delete;
    SessionWire& operator=(const SessionWire&) = delete;

    void emit(const char* event, nlohmann::json fields = nlohmann::json::object()) const {
        fields["v"] = 1;
        fields["session"] = id_;
        fields["event"] = event;
        const auto line = fields.dump() + '\n';
        for (std::size_t n = 0; n < line.size();) {
            const auto wrote = write(fd_, line.data() + n, line.size() - n);
            if (wrote < 0 && errno == EINTR) continue;
            if (wrote <= 0) std::_Exit(EXIT_FAILURE); // host is gone
            n += static_cast<std::size_t>(wrote);
        }
    }

    template<class F> void poll(F&& command) {
        char buf[4096];
        const auto n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (n == 0) std::_Exit(EXIT_FAILURE); // EOF is abandonment, never a graceful end
        if (n < 0) throw std::runtime_error("session control read failed");
        pending_.append(buf, static_cast<std::size_t>(n));
        for (;;) {
            const auto end = pending_.find('\n');
            if (std::min(end, pending_.size()) > sizeof(buf)) throw std::runtime_error("oversize session command");
            if (end == std::string::npos) return;
            const auto record = nlohmann::json::parse(pending_.begin(), pending_.begin() + end);
            pending_.erase(0, end + 1);
            if (record.at("session") != id_) { emit("rejected", {{"reason", "wrong session"}}); continue; }
            command(record.at("op").get<std::string>(), record);
        }
    }

private:
    std::string id_;
    std::string pending_;
    int fd_ = -1;
};

} // namespace omni::staged
