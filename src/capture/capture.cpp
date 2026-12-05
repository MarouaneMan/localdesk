#include "capture/capture.h"

#include <charconv>
#include <future>
#include <format>

#include "capture/stream.h"

namespace ld::capture {

Size Size::parse(const std::string& s) {
    if (s == "native") return {true, 0, 0};
    auto x = s.find('x');
    if (x == std::string::npos) fail("size must look like 1920x1080, or be \"native\"");
    auto num = [&](std::string_view v) {
        uint32_t n = 0;
        auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
        if (v.empty() || ec != std::errc{} || p != v.data() + v.size()) fail("size must look like 1920x1080, or be \"native\"");
        return n;
    };
    uint32_t w = num(std::string_view(s).substr(0, x)), h = num(std::string_view(s).substr(x + 1));
    if (w == 0 || h == 0 || w % 2 || h % 2 || w > 8192 || h > 8192) fail("size must be even, non-zero and at most 8192: " + s);
    return {false, w, h};
}

std::string Size::to_string() const { return native ? "native" : std::format("{}x{}", width, height); }

std::unique_ptr<Capture> Capture::start(const Options& opts) {
    std::unique_ptr<Capture> c(new Capture);
    c->portal_ = Portal::open(opts.input);
    int fd;
    try {
        fd = c->portal_->pipewire_fd();
    } catch (...) {
        c->portal_->close();
        throw;
    }
    c->frames_ = std::make_shared<Watch<std::optional<FrameInfo>>>();
    c->format_ = std::make_shared<Watch<std::optional<StreamFormat>>>();
    c->quit_ = std::make_shared<QuitSignal>();

    auto ready = std::make_shared<std::promise<video::Slots>>();
    auto slots = ready->get_future();
    StreamSetup setup{fd, c->portal_->node_id(), opts.verbose, opts.size, opts.backend, c->frames_, c->format_, c->quit_,
                      [ready](video::Slots s) { ready->set_value(std::move(s)); }};
    auto* error = &c->error_;
    auto frames = c->frames_;
    c->thread_ = std::thread([setup = std::move(setup), ready, error, frames] {
        pthread_setname_np(pthread_self(), "capture");
        try {
            run_stream(setup);
        } catch (...) {
            // Before `ready`: Capture::start sees it. After: stop() does.
            auto e = std::current_exception();
            try {
                ready->set_exception(e);
            } catch (const std::future_error&) {
                *error = e;
            }
        }
        frames->close();
    });
    try {
        c->slots_ = slots.get();
    } catch (...) {
        // The thread exited before it was ready; its exception says why.
        c->thread_.join();
        c->stopped_ = true;
        c->portal_->close();
        throw;
    }
    return c;
}

Capture::~Capture() {
    if (!stopped_) {
        // Without stop(): at least end the PipeWire thread. The portal session closes when its
        // D-Bus connection goes away.
        join();
    }
}

void Capture::join() {
    if (quit_) quit_->request();
    if (thread_.joinable()) thread_.join();
}

void Capture::stop() {
    stopped_ = true;
    join();
    portal_->close();
    if (error_) std::rethrow_exception(error_);
}

}  // namespace ld::capture
