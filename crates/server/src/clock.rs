use std::{sync::LazyLock, time::Instant};

static START: LazyLock<Instant> = LazyLock::new(Instant::now);

/// Microseconds since the server started, on a monotonic clock
/// (never jumps when the system time is adjusted).
pub fn now_us() -> u64 {
    START.elapsed().as_micros() as u64
}
