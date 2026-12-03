#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "bridge/bridge_core.hpp"
#include "bridge_commands.h"
#include "bridge_view_model.h"
#include "config_store.h"

class SimulatedDeviceAdapter;
class AntOutput;
class FtmsOutput;
class BleInputAdapter;
class InputSelector;

// Release and CI builds pass the unquoted version as -DSMARTFITNESS_VERSION_RAW=1.2.3
// (see .github/workflows); other builds report the development default.
#ifndef SMARTFITNESS_VERSION
#ifdef SMARTFITNESS_VERSION_RAW
#define SMARTFITNESS_STRINGIFY_(value) #value
#define SMARTFITNESS_STRINGIFY(value) SMARTFITNESS_STRINGIFY_(value)
#define SMARTFITNESS_VERSION SMARTFITNESS_STRINGIFY(SMARTFITNESS_VERSION_RAW)
#else
#define SMARTFITNESS_VERSION "0.3.0"
#endif
#endif

// Variant-neutral front-end controller: Serial console and shared command
// executor. Console lines, web API requests (web variant) and HMI actions
// (HMI variant) are all turned into Commands and run through execute() on the
// main loop, so validation and BridgeCore gating are identical for every
// front end. The *View() methods publish the view model rendered by the
// variants (JSON in the web variant, LVGL screens in the HMI variant).
class BridgeController {
public:
    BridgeController(smartfitness::BridgeCore& bridge, ConfigStore& config, SimulatedDeviceAdapter& adapter,
                     AntOutput& ant, FtmsOutput& ftms);
    // Enables real BLE input. BridgeCore must be attached to `selector`.
    void attachBleInput(InputSelector& selector, BleInputAdapter& ble);
    void begin();
    // Polls the Serial console (firmware only).
    void loop();
    std::string handleCommand(const std::string& command);
    CommandResult execute(const Command& command);
    // Validate a settings batch and optionally save it before applying it.
    CommandResult configure(const std::vector<Command>& commands);
    std::string status() const;

    // View model snapshots (built on the main loop).
    smartfitness::StatusView statusView() const;
    smartfitness::ScanView scanView() const;
    smartfitness::ConfigView configView() const;

    // Set by "restart" or a saved Wi-Fi change; the firmware reboots when idle.
    bool restartRequested() const { return restartRequested_; }
    // Set by "factory-reset": before rebooting, the firmware erases all persistent storage.
    bool factoryWipeRequested() const { return factoryWipeRequested_; }

private:
    void applyConfig();
    CommandResult stageSetting(const Command& command, BridgeConfig& config, bool& applyRuntime) const;
    bool bleSelected() const;
    CommandResult pair(const Command& command);
    smartfitness::BridgeCore& bridge_;
    ConfigStore& config_;
    SimulatedDeviceAdapter& adapter_;
    AntOutput& ant_;
    FtmsOutput& ftms_;
    InputSelector* selector_ = nullptr;
    BleInputAdapter* ble_ = nullptr;
    bool restartRequested_ = false;
    bool factoryWipeRequested_ = false;
    bool outputProtocolLogged_ = false;
    // Network settings the running Wi-Fi/web server started with (see begin()).
    std::string bootWifiSsid_;
    std::string bootWifiPassword_;
    std::string bootApPassword_;
    bool bootHttps_ = true;
    smartfitness::OutputProtocol lastOutputProtocol_ = smartfitness::OutputProtocol::Off;
    std::string input_;
    bool overflow_ = false;
};
