//! Suspend through logind (org.freedesktop.login1), like `systemctl suspend`. polkit lets
//! the user of the active local session do it without a password, so no root is needed.

use tracing::{error, info};

pub async fn suspend() {
    if let Err(e) = call().await {
        error!("suspend failed: {e}");
    }
}

async fn call() -> zbus::Result<()> {
    let bus = zbus::Connection::system().await?;
    info!("suspending the PC");
    // interactive = false: fail instead of waiting for a password prompt nobody will see.
    bus.call_method(
        Some("org.freedesktop.login1"),
        "/org/freedesktop/login1",
        Some("org.freedesktop.login1.Manager"),
        "Suspend",
        &(false,),
    )
    .await?;
    Ok(())
}
