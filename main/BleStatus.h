#pragma once

#include <cstdint>
#include <functional>
#include <string>

// BLE status and control for the relay node, without a network.
namespace blestatus {

// Built by the app, so the transport knows nothing about coils.
using StatusFn = std::function<std::string()>;

// One JSON line; the reply goes back on the reply characteristic.
using CommandFn = std::function<std::string(const std::string&)>;

// What the stack thinks it is doing, for /status.
const char* stateText();

void init(StatusFn onStatus, CommandFn onCommand);
void start();

}  // namespace blestatus
