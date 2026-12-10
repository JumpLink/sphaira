#pragma once

// remote command channel for driving sphaira from a PC on the LAN.
// only built with ENABLE_BENCH, see tools/bench/README.md.
namespace sphaira::bench {

// starts the server if /config/sphaira/bench.key holds a valid key.
void Init();
// asks the server thread to stop, does not wait.
void ExitSignal();
// stops the server thread and closes its sockets.
void Exit();

// called by the usb install screen when it is destroyed.
void OnInstallScreenClosed();

} // namespace sphaira::bench
