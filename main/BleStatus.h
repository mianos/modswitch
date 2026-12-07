#pragma once

#include <cstdint>
#include <functional>
#include <string>

// BLE status and control for the relay node, so its state can be read without a
// network and without joining an access point. Same shape as the CAN reader's
// service, different UUIDs.
namespace blestatus {

// Called whenever the snapshot is due, and when a client reads the
// characteristic. Built by the app so the transport knows nothing about coils.
using StatusFn = std::function<std::string()>;

// One JSON command line; returns the reply, which goes back on the reply
// characteristic. "" means no reply.
using CommandFn = std::function<std::string(const std::string&)>;

// What the stack reported at bring-up, for /status: "synced, 3 services"
// or the error code that stopped it. Diagnostics without a serial cable.
const char* stateText();

void init(StatusFn onStatus, CommandFn onCommand);
void start();

}  // namespace blestatus
