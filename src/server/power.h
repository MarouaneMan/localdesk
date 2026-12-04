#pragma once

namespace ld::server {

// Suspend through logind (org.freedesktop.login1), like `systemctl suspend`. polkit lets the
// user of the active local session do it without a password, so no root is needed. Logs
// failures.
void suspend();

}  // namespace ld::server
