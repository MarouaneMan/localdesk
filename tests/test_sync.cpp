#include <memory>

#include "common/sync.h"
#include "test.h"

using namespace ld;

// A subscriber is poked on every change, not only the first (the screen source's send loop
// sleeps until the capture publishes a frame).
TEST(watch_wakes_subscribers_every_time) {
    Watch<int> w;
    auto wake = std::make_shared<Wakeup>();
    w.subscribe(wake);
    for (int i = 1; i <= 3; i++) {
        w.set(i);
        CHECK(wake->wait_until(Clock::now()));
    }
    // A dropped subscriber is forgotten.
    wake.reset();
    w.set(4);
}
