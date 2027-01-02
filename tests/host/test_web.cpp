// Host tests for the shared command layer (console + web API), the API
// exchange between the web task and the main loop, JSON views and the Wi-Fi
// policy.

#include <ArduinoJson.h>

#include <algorithm>
#include <cassert>
#include <array>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "ant_output.h"
#include "ant_usb_recovery.hpp"
#include "ble_input_adapter.h"
#include "bridge/bridge_core.hpp"
#include "bridge_commands.h"
#include "config_store.h"
#include "fake_central.hpp"
#include "fake_ant.hpp"
#include "ftms_output.h"
#include "web_api.h"
#include "bridge_controller.h"
#include "captive_dns.h"
#include "firmware_update.h"
#include "web_json.h"
#include "web_request.h"
#include "wifi_policy.h"

using namespace smartfitness;
using smartfitness::testing::FakeCentral;
using smartfitness::testing::address;

namespace {

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

JsonDocument parse(const std::string& json) {
    JsonDocument document;
    const auto error = deserializeJson(document, json);
    assert(!error);
    return document;
}

struct Rig {
    std::uint32_t now = 1000;
    FakeCentral central;
    MemoryConfigBackend backend;
    BleInputAdapter ble{central, [this] { return now; }};
    SimulatedDeviceAdapter simulation;
    InputSelector selector{simulation, &ble};
    AntOutput ant;
    FtmsOutput ftms;
    ConfigStore config{backend};
    BridgeCore core;
    BridgeController ui{core, config, simulation, ant, ftms};
    NetworkStatus network;

    Rig() {
        config.begin();
        core.attach(selector, ant, ftms);
        core.begin();
        ui.attachBleInput(selector, ble);
        ui.begin();
    }

    std::string statusJson() const { return web::statusJson(ui.statusView(), network); }
    std::string scanResultsJson() const { return web::scanResultsJson(ui.scanView()); }
    std::string configJson() const { return web::configJson(ui.configView()); }
};

void testAntUsbRecovery() {
    using Recovery = smartfitness::usb_transport::AntUsbRecovery;
    using PendingWrite = smartfitness::usb_transport::AntUsbPendingWrite;
    using Endpoint = Recovery::Endpoint;
    Recovery recovery;
    assert(recovery.available());
    recovery.request(Endpoint::In);
    assert(recovery.pending(Endpoint::In) && !recovery.available());

    std::string order;
    bool haltOk = false;
    bool flushOk = true;
    bool clearOk = true;
    bool submitOk = true;
    const auto serviceIn = [&](bool busy) {
        return recovery.service(Endpoint::In, busy, [&] {
            order += 'h';
            return haltOk;
        }, [&] {
            order += 'f';
            return flushOk;
        }, [&] {
            order += 'c';
            return clearOk;
        }, [&] {
            order += 'i';
            return submitOk;
        });
    };
    assert(!serviceIn(true) && order.empty());
    assert(!serviceIn(false) && order == "h");
    haltOk = true;
    flushOk = false;
    order.clear();
    assert(!serviceIn(false) && order == "hf");
    flushOk = true;
    clearOk = false;
    order.clear();
    assert(!serviceIn(false) && order == "hfc" && !recovery.available());
    clearOk = true;
    submitOk = false;
    order.clear();
    assert(!serviceIn(false) && order == "hfci" && !recovery.available());
    submitOk = true;
    order.clear();
    assert(serviceIn(false) && order == "hfci" && recovery.available());

    recovery.request(Endpoint::Out);
    PendingWrite pendingWrite;
    const std::uint8_t message[]{0xA4, 0x01, 0x4B, 0x00};
    std::copy(message, message + sizeof(message), pendingWrite.buffer());
    pendingWrite.stage(sizeof(message));
    order.clear();
    assert(!recovery.service(Endpoint::Out, false, [&] {
        order += 'h';
        return false;
    }, [&] {
        order += 'f';
        return true;
    }, [&] {
        order += 'c';
        return true;
    }, [] {
        assert(false);
        return false;
    }));
    assert(order == "h" && pendingWrite.pending() && pendingWrite.size() == sizeof(message) &&
           std::equal(message, message + sizeof(message), pendingWrite.data()) && !recovery.available());
    order.clear();
    assert(recovery.service(Endpoint::Out, false, [&] {
        order += 'h';
        return true;
    }, [&] {
        order += 'f';
        return true;
    }, [&] {
        order += 'c';
        return true;
    }, [] {
        assert(false);
        return false;
    }));
    assert(order == "hfc" && pendingWrite.pending() && recovery.available());
    pendingWrite.complete();
    assert(!pendingWrite.pending());
}

void testConsoleParsing() {
    Command command;
    std::string error;
    assert(parseConsoleCommand("scan", command, error) && command.type == CommandType::Scan && command.durationMs == 0);
    assert(parseConsoleCommand("scan 5", command, error) && command.durationMs == 5000);
    assert(!parseConsoleCommand("scan 0", command, error) && contains(error, "1-60"));
    assert(parseConsoleCommand("sim", command, error) && command.type == CommandType::Simulate);
    assert(parseConsoleCommand("pair c0:11:22:33:44:55", command, error) && command.type == CommandType::Pair);
    assert(command.adapterId.empty() && !command.addressTypeGiven);
    assert(command.address == address("c0:11:22:33:44:55"));
    assert(parseConsoleCommand("pair C0:11:22:33:44:55 echelon random", command, error));
    assert(command.adapterId == "echelon" && command.addressTypeGiven && command.address.type == 1);
    assert(parseConsoleCommand("pair c0:11:22:33:44:55 auto", command, error) && command.adapterId.empty());
    assert(!parseConsoleCommand("pair nope", command, error) && contains(error, "usage"));
    assert(!parseConsoleCommand("pair c0:11:22:33:44:55 ftms weird", command, error));
    assert(parseConsoleCommand("wifi Home secret-pass", command, error));
    assert(command.type == CommandType::Wifi && command.text == "Home" && command.text2 == "secret-pass");
    assert(parseConsoleCommand("resistance 40", command, error) && command.control == Control::Resistance);
    assert(command.value == 40.0F);
    assert(parseConsoleCommand("restart", command, error) && command.type == CommandType::Restart);
    assert(!parseConsoleCommand("bogus", command, error) && error == "unknown command; type help");
    assert(!parseConsoleCommand("bogus 1", command, error) && error == "unknown command; type help");
}

void testConsoleBlePairing() {
    Rig rig;
    assert(contains(rig.ui.status(), "input=sim link=idle"));
    assert(rig.ui.handleCommand("connect") == "no paired device; scan and pair first");
    assert(rig.ui.handleCommand("scan 5") == "scanning for 5 s");
    assert(rig.central.lastScanDuration == 5000);
    rig.central.advertise(address("aa:00:00:00:00:21"), "KICKR CORE 1234", {0x1826, 0x1818});
    rig.central.advertise(address("aa:00:00:00:00:22"), "Mystery", {});
    rig.core.loop();
    const std::string list = rig.ui.handleCommand("scan-results");
    assert(contains(list, "2 device(s)") && contains(list, "type=ftms") && contains(list, "type=?"));

    // Unknown device type needs an explicit adapter; unknown adapters are refused.
    assert(rig.ui.handleCommand("pair aa:00:00:00:00:22") == "device type not detected; choose an adapter");
    assert(rig.ui.handleCommand("pair aa:00:00:00:00:22 nosuch") == "unknown adapter: nosuch");
    assert(rig.backend.writes() == 0);

    const std::string paired = rig.ui.handleCommand("pair aa:00:00:00:00:21");
    assert(paired == "paired KICKR CORE 1234 (aa:00:00:00:00:21) as ftms; connecting");
    // Pairing persists immediately, enables the BLE input and connects.
    assert(rig.backend.writes() == 1);
    assert(rig.config.config().ftmsInput && rig.config.config().pairedAdapterId == "ftms");
    assert(rig.config.config().pairedDeviceName == "KICKR CORE 1234");
    assert(rig.selector.source() == InputSelector::Source::Ble);
    assert(rig.central.connects.size() == 1 && rig.central.connects.back().address == address("aa:00:00:00:00:21"));
    assert(contains(rig.ui.status(), "input=ble link=connecting paired=aa:00:00:00:00:21/ftms"));

    // Control is gated by BridgeCore until the trainer grants control.
    assert(rig.ui.handleCommand("power 200") == "control: disconnected");
    rig.central.pushEvent(ble::CentralEventType::ReadResult, 0, 0, {0x02, 0x44, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00});
    rig.central.pushEvent(ble::CentralEventType::Connected, 0x11);
    rig.central.pushEvent(ble::CentralEventType::Notification, 0, 4, {0x80, 0x00, 0x01});
    rig.central.pushEvent(ble::CentralEventType::Notification, 0, 0,
                          {0x44, 0x02, 0xC4, 0x09, 0xA0, 0x00, 0x96, 0x00, 0x78});
    rig.core.loop();
    assert(rig.ui.handleCommand("power 200") == "control: applied");
    assert(rig.ui.handleCommand("resistance 20") == "control: unsupported control");

    // Reboot: the paired device is restored and auto-connected.
    {
        std::uint32_t now = 5000;
        FakeCentral central;
        BleInputAdapter ble(central, [&now] { return now; });
        SimulatedDeviceAdapter simulation;
        InputSelector selector(simulation, &ble);
        AntOutput ant;
        FtmsOutput ftms;
        ConfigStore config(rig.backend);
        BridgeCore core;
        BridgeController ui(core, config, simulation, ant, ftms);
        assert(config.begin() == ConfigLoadResult::Loaded);
        core.attach(selector, ant, ftms);
        core.begin();
        ui.attachBleInput(selector, ble);
        ui.begin();
        assert(selector.source() == InputSelector::Source::Ble);
        assert(ble.linkState() == BleInputAdapter::LinkState::Probing && central.connects.empty());
        central.advertise(address("aa:00:00:00:00:21"), "KICKR CORE 1234", {0x1826});
        core.loop();
        now += 500;
        core.loop();
        assert(central.connects.size() == 1 && central.connects.back().address == address("aa:00:00:00:00:21"));
        assert(ble.pairedDevice().adapterId == "ftms" && ble.pairedDevice().name == "KICKR CORE 1234");
    }

    // "sim" switches to the simulation without forgetting the pairing.
    assert(contains(rig.ui.handleCommand("sim"), "simulation connected"));
    assert(rig.selector.source() == InputSelector::Source::Simulation);
    assert(rig.ble.linkState() == BleInputAdapter::LinkState::Idle);
    assert(rig.config.config().pairedSource.valid && !rig.config.config().ftmsInput);
    assert(contains(rig.ui.handleCommand("connect"), "connecting"));
    assert(rig.selector.source() == InputSelector::Source::Ble);

    // Unpair clears and persists, back to the simulation source.
    rig.ui.handleCommand("unpair");
    assert(!rig.config.config().pairedSource.valid && rig.config.config().pairedAdapterId.empty());
    assert(!rig.ble.pairedDevice().valid);
    assert(rig.selector.source() == InputSelector::Source::Simulation);
    ConfigStore rebooted(rig.backend);
    rebooted.begin();
    assert(!rebooted.config().pairedSource.valid);
}

void testPairOverrideAndExclusion() {
    Rig rig;
    // Not in the scan results: works with an explicit adapter and address type.
    assert(rig.ui.handleCommand("pair aa:00:00:00:00:31") == "device not in scan results; choose an adapter");
    assert(contains(rig.ui.handleCommand("pair aa:00:00:00:00:31 hrs random"), "as hrs"));
    assert(rig.config.config().pairedSource.addressType == 1);
    // Override of a detected type.
    rig.ui.handleCommand("scan");
    rig.central.advertise(address("aa:00:00:00:00:32"), "KICKR", {0x1826});
    rig.core.loop();
    assert(contains(rig.ui.handleCommand("pair aa:00:00:00:00:32 cps"), "as cps"));
    assert(rig.ble.pairedDevice().adapterId == "cps");
    // The FTMS output's own client is never paired.
    rig.ble.setExcludedPeer(address("aa:00:00:00:00:33"), true);
    assert(contains(rig.ui.handleCommand("pair aa:00:00:00:00:33 ftms"), "refusing"));
    rig.central.own = address("aa:00:00:00:00:34");
    assert(contains(rig.ui.handleCommand("pair aa:00:00:00:00:34 ftms"), "refusing"));
    // Storage failure is reported and nothing changes.
    rig.backend.failWrites = true;
    assert(rig.ui.handleCommand("pair aa:00:00:00:00:35 hrs") == "pairing not persisted (storage write failed)");
    assert(rig.ble.pairedDevice().adapterId == "cps");
    // A failed unpair keeps the pairing everywhere instead of forgetting it only until the next boot.
    assert(contains(rig.ui.handleCommand("unpair"), "unpair not persisted (storage write failed); pairing kept"));
    assert(rig.config.hasPairedDevice() && rig.ble.pairedDevice().adapterId == "cps");
    assert(parse(rig.statusJson())["input"]["paired"]["adapter"] == "cps");
    rig.backend.failWrites = false;
    assert(!contains(rig.ui.handleCommand("unpair"), "not persisted"));
    assert(!rig.config.hasPairedDevice() && !rig.ble.pairedDevice().valid);
    ConfigStore rebooted(rig.backend);
    rebooted.begin();
    assert(!rebooted.hasPairedDevice());
}

void testWifiCommands() {
    Rig rig;
    assert(!rig.ui.configView().networkRestartPending);
    assert(rig.ui.handleCommand("wifi Home short") == "password must be empty or 8-63 printable characters");
    assert(rig.ui.handleCommand("wifi Home secret-pass") == "wifi: Home; save and restart to apply");
    assert(rig.ui.configView().networkRestartPending);
    assert(parse(rig.configJson())["networkRestartPending"] == true);
    assert(rig.ui.handleCommand("wifi-clear") == "wifi cleared (access point only); save and restart to apply");
    assert(!rig.ui.configView().networkRestartPending);  // back to the settings the bridge runs with
    assert(rig.ui.handleCommand("https off") == "https off; save and restart to apply");
    assert(rig.ui.configView().networkRestartPending);
    assert(rig.ui.handleCommand("https on") == "https on; save and restart to apply");
    assert(rig.ui.handleCommand("wifi Home secret-pass") == "wifi: Home; save and restart to apply");
    assert(rig.config.config().wifiSsid == "Home" && rig.config.config().wifiPassword == "secret-pass");
    assert(rig.ui.handleCommand("ap-pass 1234") == "access point password must be 8-63 printable ASCII characters");
    assert(rig.ui.handleCommand("ap-pass new-ap-pass") == "access point password set; save and restart to apply");
    assert(rig.ui.handleCommand("save") == "configuration saved");
    assert(rig.ui.handleCommand("wifi-clear") == "wifi cleared (access point only); save and restart to apply");
    assert(rig.config.config().wifiSsid.empty() && rig.config.hasUnsavedChanges());
    assert(!rig.ui.restartRequested());
    assert(rig.ui.handleCommand("restart") == "restarting" && rig.ui.restartRequested());
}

void testOutputProfiles() {
    Rig rig;
    assert(parse(rig.configJson())["ftmsOutputProfile"] == "auto");
    auto status = parse(rig.statusJson());
    assert(status["input"]["profile"] == "bike");
    assert(status["ftmsOutput"]["profile"] == "bike");
    assert(status["ftmsOutput"]["override"] == "auto");
    assert(rig.statusJson().find("\"elapsed\"") == std::string::npos);
    assert(contains(rig.ui.handleCommand("help"), "ftms-profile"));
    for (const std::string value : {"auto", "bike", "treadmill", "cross-trainer", "rower"}) {
        Command command;
        std::string error;
        assert(parseConsoleCommand("ftms-profile " + value, command, error));
        assert(command.type == CommandType::FtmsProfile && command.text == value);
        assert(rig.ui.execute(command).ok);
        FtmsOutputProfile profile;
        assert(parseFtmsOutputProfile(value, profile));
        assert(rig.config.config().ftmsOutputProfile == profile);
        assert(rig.ftms.profile() == effectiveOutputProfile(profile, rig.core.trainerState().profile));
        status = parse(rig.statusJson());
        assert(status["ftmsOutput"]["override"].as<std::string>() == value);
        assert(status["ftmsOutput"]["profile"].as<std::string>() == machineProfileName(rig.ftms.profile()));
        assert(contains(rig.ui.status(), std::string("input-profile=bike output-profile=") +
                        machineProfileName(rig.ftms.profile())));
        assert(parse(rig.configJson())["ftmsOutputProfile"].as<std::string>() == value);
    }
    for (const std::string value : {"", "AUTO", "elliptical", "bike ", "treadmill extra"}) {
        Command command;
        std::string error;
        assert(!parseConsoleCommand("ftms-profile " + value, command, error));
        command.type = CommandType::FtmsProfile;
        command.text = value;
        assert(!rig.ui.execute(command).ok);
        assert(rig.config.config().ftmsOutputProfile == FtmsOutputProfile::Rower);
    }
    assert(contains(rig.ui.handleCommand("ftms-profile treadmill"), "output-profile=treadmill"));
    assert(rig.config.hasUnsavedChanges());
    assert(rig.ui.handleCommand("save") == "configuration saved");
    rig.ui.handleCommand("ftms-profile bike");
    assert(contains(rig.ui.handleCommand("load"), "output-profile=treadmill"));
    assert(rig.ftms.profile() == MachineProfile::Treadmill);
    assert(contains(rig.ui.handleCommand("factory-reset"), "ftms-profile=auto"));
    assert(rig.ftms.profile() == MachineProfile::IndoorBike);

    rig.ui.handleCommand("output off");
    ApiExchange api;
    for (const std::string value : {"auto", "bike", "treadmill", "cross-trainer", "rower"}) {
        const auto response = api.submit("config", "{\"ftmsOutputProfile\":\"" + value + "\",\"save\":true}");
        assert(response.status == 202);
        const auto id = parse(response.body)["id"].as<std::uint32_t>();
        assert(api.process(rig.ui).size() == 1);
        assert(parse(api.result(id).body)["ok"] == true);
        ConfigStore rebooted(rig.backend);
        assert(rebooted.begin() == ConfigLoadResult::Loaded);
        assert(std::string(ftmsOutputProfileName(rebooted.config().ftmsOutputProfile)) == value);
        api.publish(ApiExchange::Snapshot::Status, rig.statusJson());
        assert(parse(api.snapshot(ApiExchange::Snapshot::Status))["ftmsOutput"]["override"].as<std::string>() == value);
    }
    for (const std::string body : {R"({"ftmsOutputProfile":"invalid"})", R"({"ftmsOutputProfile":3})",
                                   R"({"ftmsOutputProfile":null})", R"({"ftmsOutputProfile":false})",
                                   R"({"ftmsOutputProfile":"bike\u0000"})", R"({"ftmsOutputProfile":""})",
                                   R"({"ftmsName":"Changed","ftmsOutputProfile":"invalid","save":true})"}) {
        const auto previous = rig.config.config();
        assert(api.submit("config", body).status == 400);
        assert(rig.config.config() == previous);
    }
    const auto omitted = api.submit("config", R"({"outputProtocol":"off"})");
    assert(omitted.status == 202);
    api.process(rig.ui);
    assert(rig.config.config().ftmsOutputProfile == FtmsOutputProfile::Rower);
    rig.ui.handleCommand("ftms-profile auto");
    for (const auto profile : {MachineProfile::Treadmill, MachineProfile::CrossTrainer, MachineProfile::Rower}) {
        TrainerState input;
        input.connected = true;
        input.profile = profile;
        input.capabilities.setMetric(Metric::ElapsedTime, true);
        input.setSample(Metric::ElapsedTime, 321, true);
        rig.core.setTrainerState(input);
        rig.ftms.publishTrainerState(input);
        status = parse(rig.statusJson());
        assert(status["input"]["profile"].as<std::string>() == machineProfileName(profile));
        assert(status["telemetry"]["elapsed"] == 321);
        assert(status["telemetry"].as<JsonObjectConst>().size() == 1);
        assert(status["ftmsOutput"]["profile"].as<std::string>() ==
               machineProfileName(effectiveOutputProfile(FtmsOutputProfile::Auto, profile)));
        assert(contains(rig.ui.status(), std::string("input-profile=") + machineProfileName(profile)));
    }
}

void testApiParsing() {
    std::vector<Command> commands;
    std::string error;
    assert(parseApiRequest("scan", "", commands, error) && commands[0].type == CommandType::Scan);
    assert(parseApiRequest("scan", R"({"seconds":15})", commands, error) && commands[0].durationMs == 15000);
    assert(parseApiRequest("scan", R"({"action":"stop"})", commands, error) &&
           commands[0].type == CommandType::ScanStop);
    assert(!parseApiRequest("scan", R"({"seconds":"15"})", commands, error) && contains(error, "seconds"));
    assert(!parseApiRequest("scan", R"({"seconds":600})", commands, error));
    assert(!parseApiRequest("scan", R"({"action":"go"})", commands, error));

    assert(parseApiRequest("pair", R"({"address":"aa:00:00:00:00:01","adapter":"echelon","addressType":"random"})",
                           commands, error));
    assert(commands[0].type == CommandType::Pair && commands[0].adapterId == "echelon" && commands[0].address.type == 1);
    assert(parseApiRequest("pair", R"({"address":"aa:00:00:00:00:01","adapter":"auto"})", commands, error) &&
           commands[0].adapterId.empty());
    assert(!parseApiRequest("pair", R"({"adapter":"ftms"})", commands, error) && contains(error, "address"));
    assert(!parseApiRequest("pair", R"({"address":"aa:00:00:00:00:01","addressType":"x"})", commands, error));
    assert(!parseApiRequest("pair", R"({"address":42})", commands, error) && error == "address must be a string");

    assert(parseApiRequest("control", R"({"control":"power","value":250})", commands, error));
    assert(commands[0].type == CommandType::Control && commands[0].value == 250.0F);
    assert(parseApiRequest("control", R"({"control":"incline","value":-2.5})", commands, error));
    assert(commands[0].control == Control::Incline && commands[0].value == -2.5F);
    assert(!parseApiRequest("control", R"({"control":"power","value":"250"})", commands, error));
    assert(!parseApiRequest("control", R"({"control":"turbo","value":1})", commands, error));
    assert(!parseApiRequest("control", R"({"control":"power"})", commands, error));

    assert(parseApiRequest("config", R"({"ftmsOutputServices":7,"antOutputServices":6,"save":true})",
                           commands, error));
    assert(commands.size() == 3);
    assert(commands[0].type == CommandType::SetOutputServices && commands[0].text == "ftms" &&
           commands[0].serviceMask == 7);
    assert(commands[1].type == CommandType::SetOutputServices && commands[1].text == "ant" &&
           commands[1].serviceMask == 6);
    assert(commands[2].type == CommandType::Save);
    for (unsigned mask = 0; mask <= 31; ++mask) {
        const auto text = std::to_string(mask);
        assert(parseApiRequest("config", "{\"antOutputServices\":" + text + "}", commands, error));
        assert(commands.size() == 1 && commands[0].serviceMask == mask);
        assert(parseApiRequest("config", "{\"ftmsOutputServices\":" + text + "}", commands, error) ==
               (mask == 0 || (mask & 1U) != 0));
    }
    for (const auto* value : {"null", "true", "false", "\"7\"", "-1", "1.5", "32", "256", "{}", "[]"}) {
        for (const auto* key : {"ftmsOutputServices", "antOutputServices"}) {
            assert(!parseApiRequest("config", std::string("{\"") + key + "\":" + value + "}", commands, error));
        }
    }

    assert(parseApiRequest("config",
                           R"({"ftmsName":"Garage","outputProtocol":"ant-fec","ftmsInput":true,"wifiSsid":"Home",)"
                           R"("wifiPassword":"secret-pass","apPassword":"ap-password","save":true})",
                           commands, error));
    assert(commands.size() == 6);
    assert(commands[0].type == CommandType::FtmsName && commands[0].text == "Garage");
    assert(commands[1].type == CommandType::OutputProtocol && commands[1].text == "ant-fec");
    assert(commands[2].type == CommandType::FtmsInput && commands[2].flag);
    assert(commands[3].type == CommandType::Wifi && commands[3].text2 == "secret-pass" && !commands[3].flag);
    assert(commands[4].type == CommandType::ApPassword);
    assert(commands[5].type == CommandType::Save);
    assert(parseApiRequest("config", R"({"apPassword":"ap-password","https":false,"save":true})", commands, error));
    assert(commands.size() == 3 && commands[1].type == CommandType::Https && !commands[1].flag);
    assert(commands[2].type == CommandType::Save);
    assert(parseApiRequest("config", R"({"https":true})", commands, error) && commands[0].flag);
    assert(!parseApiRequest("config", R"({"https":"off"})", commands, error) && contains(error, "true or false"));
    assert(parseApiRequest("config", R"({"wifiSsid":"Home"})", commands, error) && commands[0].flag);  // keep password
    assert(parseApiRequest("config", R"({"wifiSsid":""})", commands, error) &&
           commands[0].type == CommandType::WifiClear);
    assert(!parseApiRequest("config", R"({"wifiPassword":"secret-pass"})", commands, error));
    for (const auto& password : {std::string("short"), std::string(64, 'a'), std::string("invalid\npass")}) {
        JsonDocument body;
        body["apPassword"] = password;
        std::string json;
        serializeJson(body, json);
        assert(!parseApiRequest("config", json, commands, error));
        assert(contains(error, "8-63 printable ASCII"));
    }
    assert(parseApiRequest("config", R"({"apPassword":"12345678"})", commands, error));
    assert(!parseApiRequest("config", R"({"apPassword":"12345678\u0000bad"})", commands, error));
    assert(contains(error, "NUL"));
    assert(!parseApiRequest("pair", R"({"address":"aa:00:00:00:00:01\u0000bad"})", commands, error));
    assert(!parseApiRequest("config", R"({"ftmsInput":"yes"})", commands, error) && contains(error, "true or false"));
    assert(!parseApiRequest("config", R"({"outputProtocol":"usb"})", commands, error));
    assert(error == "outputProtocol must be off, ble-ftms, ant-fec or both");
    assert(parseApiRequest("config", R"({"outputProtocol":"both"})", commands, error));
    assert(commands[0].type == CommandType::OutputProtocol && commands[0].text == "both");
    assert(!parseApiRequest("config", R"({"outputProtocol":true})", commands, error));
    assert(!parseApiRequest("config", R"({"ant":true})", commands, error) && error == "unknown field: ant");
    assert(!parseApiRequest("config", R"({"ftmsOutput":true})", commands, error));
    assert(!parseApiRequest("config", R"({"unknown":1})", commands, error) && error == "unknown field: unknown");
    assert(!parseApiRequest("config", "{}", commands, error) && error == "no settings given");
    assert(!parseApiRequest("config", R"({"ftmsName":")" + std::string(80, 'x') + "\"}", commands, error));

    assert(parseApiRequest("unpair", "{}", commands, error) && commands[0].type == CommandType::Unpair);
    assert(parseApiRequest("factory-reset", "", commands, error) && commands[0].type == CommandType::FactoryReset);
    assert(!parseApiRequest("unpair", R"({"x":1})", commands, error));
    assert(!parseApiRequest("control", "[1,2]", commands, error) && error == "expected a JSON object");
    assert(!parseApiRequest("control", "{bad json", commands, error) && contains(error, "invalid JSON"));
    assert(!parseApiRequest("config", R"({"ftmsName":{"a":{"b":1}}})", commands, error));
    assert(!parseApiRequest("nope", "{}", commands, error) && error == "unknown endpoint");
}

void testApiExchange() {
    FakeAntTransport antTransport;
    Rig rig;
    rig.ant.setTransport(&antTransport);
    ApiExchange api;
    assert(api.submit("control", "{bad").status == 400);
    assert(api.submit("control", std::string(ApiExchange::kMaxBodySize + 1, ' ')).status == 413);

    const auto accepted = api.submit("control", R"({"control":"power","value":150})");
    assert(accepted.status == 202);
    const auto id = parse(accepted.body)["id"].as<std::uint32_t>();
    assert(api.result(id).status == 202);  // pending until the loop runs
    assert(api.result(9999).status == 404);

    // Nothing touched the core yet; the loop executes the job.
    const auto messages = api.process(rig.ui);
    assert(messages.size() == 1);
    const auto result = api.result(id);
    assert(result.status == 200 && result.body == messages[0]);
    auto document = parse(result.body);
    assert(document["type"] == "result" && document["ok"] == false);
    assert(document["message"] == "control: disconnected");  // rejection reason from BridgeCore

    rig.ui.handleCommand("sim");
    const auto applied = parse(api.submit("control", R"({"control":"power","value":150})").body)["id"].as<std::uint32_t>();
    api.process(rig.ui);
    document = parse(api.result(applied).body);
    assert(document["ok"] == true && document["message"] == "control: applied");

    // A rejected command stops the job (save is not executed).
    const auto writes = rig.backend.writes();
    const auto rejected = parse(api.submit("config", R"({"ftmsName":"bad\u0001","save":true})").body)["id"].as<std::uint32_t>();
    api.process(rig.ui);
    document = parse(api.result(rejected).body);
    assert(document["ok"] == false && document["message"] == "expected printable ASCII");
    assert(rig.backend.writes() == writes);

    const auto saved = parse(api.submit("config", R"({"ftmsName":"Garage","save":true})").body)["id"].as<std::uint32_t>();
    api.process(rig.ui);
    document = parse(api.result(saved).body);
    assert(document["ok"] == true && document["message"] == "ftms name: Garage; configuration saved");

    const auto services = api.submit("config", R"({"ftmsOutputServices":7,"antOutputServices":6,"save":true})");
    assert(services.status == 202 && rig.config.config().ftmsOutputServices == 0);
    const auto servicesId = parse(services.body)["id"].as<std::uint32_t>();
    api.process(rig.ui);
    assert(parse(api.result(servicesId).body)["ok"] == true);
    assert(rig.config.config().ftmsOutputServices == 7 && rig.config.config().antOutputServices == 6);
    ConfigStore restored(rig.backend);
    assert(restored.begin() == ConfigLoadResult::Loaded);
    assert(restored.config().ftmsOutputServices == 7 && restored.config().antOutputServices == 6);
    rig.core.setTrainerState(TrainerState{});
    const auto unchanged = api.submit("config", R"({"ftmsOutputServices":7,"antOutputServices":6,"save":true})");
    assert(unchanged.status == 202);
    api.process(rig.ui);
    assert(parse(api.result(parse(unchanged.body)["id"].as<std::uint32_t>()).body)["ok"] == true);
    const auto previousWrites = rig.backend.writes();
    const auto unavailable = api.submit("config", R"({"ftmsOutputServices":17,"save":true})");
    assert(unavailable.status == 202);  // Valid syntax; bike data cannot supply running-speed output.
    api.process(rig.ui);
    assert(parse(api.result(parse(unavailable.body)["id"].as<std::uint32_t>()).body)["ok"] == false);
    assert(rig.backend.writes() == previousWrites && rig.config.config().ftmsOutputServices == 7);

    // A later rejection or failed persistence must leave the running config
    // and unrelated unsaved edits alone, even if a subsequent save succeeds.
    rig.ui.handleCommand("wifi Pending");
    const auto beforeBatch = rig.config.config();
    ApiExchange configApi;
    const auto request = [&](const char* body) {
        const auto submission = configApi.submit("config", body);
        assert(submission.status == 202);
        configApi.process(rig.ui);
        return configApi.result(parse(submission.body)["id"].as<std::uint32_t>()).body;
    };
    for (const char* body : {
             R"({"ftmsOutputProfile":"rower","ftmsName":"Rejected","wifiSsid":"New","wifiPassword":"short","save":true})",
             R"({"ftmsOutputProfile":"rower","ftmsName":"Rejected","ftmsOutputServices":17})",
         }) {
        assert(parse(request(body))["ok"] == false);
        assert(rig.config.config() == beforeBatch && rig.config.hasUnsavedChanges());
        assert(rig.ftms.deviceName() == "Garage" && rig.ftms.profile() != MachineProfile::Rower);
        assert(rig.backend.writes() == previousWrites);
    }
    rig.backend.failWrites = true;
    assert(parse(request(R"({"ftmsName":"Not saved","save":true})"))["message"] ==
           "save failed (storage write failed)");
    assert(rig.config.config() == beforeBatch && rig.ftms.deviceName() == "Garage");
    rig.backend.failWrites = false;
    assert(parse(request(R"({"save":true})"))["ok"] == true);
    assert(restored.load() == ConfigLoadResult::Loaded && restored.config() == beforeBatch);
    assert(parse(request(R"({"ftmsName":"Preview"})"))["ok"] == true);
    assert(rig.ftms.deviceName() == "Preview" && rig.config.hasUnsavedChanges());
    assert(restored.load() == ConfigLoadResult::Loaded && restored.config() == beforeBatch);

    // Bounded queue: overflow returns 503 and is counted; the loop drains at most maxJobs per call.
    for (std::size_t index = 0; index < ApiExchange::kQueueCapacity; ++index)
        assert(api.submit("disconnect", "").status == 202);
    const auto busy = api.submit("disconnect", "");
    assert(busy.status == 503 && api.droppedRequests() == 1);
    assert(api.process(rig.ui, 2).size() == 2);
    assert(api.process(rig.ui, 100).size() == ApiExchange::kQueueCapacity - 2);

    // Result ring keeps the latest kResultCapacity entries.
    assert(api.result(id).status == 200);
    for (std::size_t index = 0; index < ApiExchange::kResultCapacity; ++index) {
        assert(api.submit("disconnect", "").status == 202);
        api.process(rig.ui);
    }
    assert(api.result(id).status == 404);

    // Snapshots.
    assert(api.snapshot(ApiExchange::Snapshot::Status) == "{}");
    api.publish(ApiExchange::Snapshot::Status, rig.statusJson());
    assert(parse(api.snapshot(ApiExchange::Snapshot::Status))["type"] == "status");
}

void testApiExchangeThreads() {
    Rig rig;
    ApiExchange api;
    std::vector<std::uint32_t> ids;
    std::thread web([&] {
        for (int index = 0; index < 200; ++index) {
            const auto response = api.submit("control", R"({"control":"power","value":100})");
            if (response.status == 202) ids.push_back(parse(response.body)["id"].as<std::uint32_t>());
            (void)api.snapshot(ApiExchange::Snapshot::Status);
        }
    });
    std::size_t processed = 0;
    for (int index = 0; index < 2000; ++index) {
        processed += api.process(rig.ui).size();
        api.publish(ApiExchange::Snapshot::Status, rig.statusJson());
    }
    web.join();
    processed += api.process(rig.ui, 100).size();
    assert(processed == ids.size());
    assert(ids.size() + api.droppedRequests() == 200);
}

void testApiBleQueueRejections() {
    Rig rig;
    ApiExchange api;
    const auto execute = [&](const std::string& endpoint, const std::string& body) {
        const auto response = api.submit(endpoint, body);
        assert(response.status == 202);
        const auto id = parse(response.body)["id"].as<std::uint32_t>();
        api.process(rig.ui);
        return parse(api.result(id).body);
    };
    rig.ui.handleCommand("scan");
    rig.central.acceptStop = false;
    auto result = execute("scan", R"({"action":"stop"})");
    assert(result["ok"] == false);
    assert(contains(result["message"].as<std::string>(), "rejected"));

    rig.central.acceptStop = true;
    rig.central.acceptConnect = false;
    assert(rig.ble.startScan());
    rig.central.advertise(address("aa:00:00:00:00:21"), "Bike", {0x1826});
    rig.core.loop();
    result = execute("pair", R"({"address":"aa:00:00:00:00:21","adapter":"ftms"})");
    assert(result["ok"] == false);
    assert(contains(result["message"].as<std::string>(), "connection request rejected"));
    assert(rig.config.config().pairedSource.valid);  // Pairing remains persisted for a later retry.

    result = execute("connect", "{}");
    assert(result["ok"] == false);
    rig.central.acceptConnect = true;
    result = execute("connect", "{}");
    assert(result["ok"] == true);
    rig.central.acceptDisconnect = false;
    result = execute("disconnect", "{}");
    assert(result["ok"] == false);
    assert(contains(result["message"].as<std::string>(), "disconnect request rejected"));
    assert(parse(rig.statusJson())["input"]["dropped"]["commands"].as<unsigned>() >= 4);
}

void testJsonViews() {
    Rig rig;
    rig.ui.handleCommand("wifi Home secret-pass");
    rig.ui.handleCommand("ap-pass super-secret-ap");
    const std::string config = rig.configJson();
    assert(!contains(config, "secret-pass") && !contains(config, "super-secret-ap"));
    auto document = parse(config);
    assert(document["wifiSsid"] == "Home" && document["wifiPasswordSet"] == true);
    assert(document["apPasswordDefault"] == false && document["ftmsName"] == FtmsOutput::kDefaultName);
    assert(document["outputProtocol"] == "ble-ftms" && document["antAvailable"] == false);
    assert(document["ftmsOutputServices"] == 0 && document["antOutputServices"] == 0);
    assert(document["unsaved"] == true);
    assert(document["https"] == true);
    rig.ui.handleCommand("https off");
    assert(parse(rig.configJson())["https"] == false && !rig.config.config().httpsEnabled);
    rig.ui.handleCommand("https on");
    assert(parse(rig.configJson())["https"] == true);

    rig.ui.handleCommand("scan");
    rig.central.advertise(address("aa:00:00:00:00:41"), "ECH-SPORT-1", {});
    rig.core.loop();
    document = parse(rig.scanResultsJson());
    assert(document["scanning"] == true && document["devices"].size() == 1);
    assert(document["devices"][0]["address"] == "aa:00:00:00:00:41");
    assert(document["devices"][0]["adapter"] == "echelon");
    assert(document["devices"][0]["label"] == "ECH-SPORT-1");
    assert(document["devices"][0]["relevant"] == true);
    assert(document["adapters"].size() > 5);

    rig.ui.handleCommand("sim");
    rig.ui.handleCommand("power 180");
    rig.network = {"ap", "SmartFitness-ABCD", "192.168.4.1", "smartfitness", 1};
    document = parse(rig.statusJson());
    assert(document["state"] == "control-ready" && document["input"]["source"] == "simulation");
    assert(document["telemetry"]["power"].is<double>() && document["telemetry"]["heartRate"].is<double>());
    assert(document["target"]["control"] == "power" && document["target"]["value"] == 180);
    assert(document["controls"].size() == 4 && document["canControl"] == true);
    assert(document["network"]["ip"] == "192.168.4.1" && document["input"]["paired"].isNull());
    assert(document["ftmsOutput"]["advertising"] == true && document["outputProtocol"] == "ble-ftms");
    assert(document["antOutput"]["enabled"] == false && document["antOutput"]["available"] == false);
    assert(document["antOutput"]["link"] == "disabled");
    assert(document["ftmsOutput"]["services"].is<JsonArray>());
    assert(document["antOutput"]["channels"].is<JsonArray>());
    assert(document["input"]["dropped"]["scans"] == 0);
    assert(document["input"]["dropped"]["events"] == 0);
    assert(document["input"]["dropped"]["notifications"] == 0);
    assert(document["input"]["dropped"]["commands"] == 0);
    assert(contains(rig.ui.status(), "dropped(scans=0,events=0,notifications=0,commands=0)"));

    auto view = rig.ui.statusView();
    view.ftmsOutput.restartRequired = true;
    view.input.paired.valid = true;
    view.input.paired.advertisedServices = {"00001826-0000-1000-8000-00805f9b34fb",
                                          "12345678-1234-5678-9abc-def012345678"};
    view.input.paired.subscriptions = {
        {"00001826-0000-1000-8000-00805f9b34fb", "00002ad2-0000-1000-8000-00805f9b34fb", "ok", false, ""},
        {"00001826-0000-1000-8000-00805f9b34fb", "00002ad9-0000-1000-8000-00805f9b34fb", "pending", true, ""},
        {"0000180d-0000-1000-8000-00805f9b34fb", "00002a37-0000-1000-8000-00805f9b34fb", "failed", false, "not-found"}};
    view.ftmsOutput.services = {{"ftms", "FTMS", true, true, true}, {"cps", "CPS", false, false, false}};
    view.antOutput.channels = {{"fec", "FE-C", 17, true, true}, {"hr", "HR", 120, false, false}};
    view.antOutput.channels[0].available = true;
    view.antOutput.error = "insufficient-channels";
    view.antOutput.channelLimit = 1;
    document = parse(web::statusJson(view, rig.network));
    const auto paired = document["input"]["paired"];
    assert(paired["advertisedServices"].size() == 2);
    assert(paired["advertisedServices"][0] == "00001826-0000-1000-8000-00805f9b34fb");
    assert(paired["advertisedServices"][1] == "12345678-1234-5678-9abc-def012345678");
    assert(paired["advertisedServiceNames"]["00001826-0000-1000-8000-00805f9b34fb"] == "FTMS");
    assert(paired["subscriptions"].size() == 3);
    assert(paired["subscriptions"][0]["state"] == "ok");
    assert(paired["subscriptions"][1]["state"] == "pending" && paired["subscriptions"][1]["indicate"] == true);
    assert(paired["subscriptions"][2]["state"] == "failed");
    assert(paired["subscriptions"][0]["characteristicName"] == "Indoor Bike Data");
    assert(paired["subscriptions"][1]["characteristicName"] == "Fitness Machine Control Point");
    assert(paired["subscriptions"][2]["characteristicName"] == "Heart Rate Measurement");
    assert(paired["subscriptions"][0]["reason"] == "" && paired["subscriptions"][2]["reason"] == "not-found");
    assert(document["ftmsOutput"]["services"][0]["active"] == true);
    assert(document["ftmsOutput"]["restartRequired"] == true);
    assert(document["ftmsOutput"]["services"][1]["available"] == false);
    assert(document["antOutput"]["channels"][0]["deviceType"] == 17);
    assert(document["antOutput"]["channels"][1]["open"] == false);
    assert(document["antOutput"]["channels"][0]["available"] == true);
    assert(document["antOutput"]["channels"][1]["available"] == false);
    assert(document["antOutput"]["error"] == "insufficient-channels");
    assert(document["antOutput"]["channelLimit"] == 1);
    const auto ftmsService = document["ftmsOutput"]["services"][0];
    assert(ftmsService["uuid"] == "1826" && ftmsService["characteristics"].size() == 9);
    assert(ftmsService["characteristics"][1]["uuid"] == "2ad2");
    assert(ftmsService["characteristics"][1]["name"] == "Indoor Bike Data");
    assert(ftmsService["characteristics"][1]["properties"] == "notify");
    assert(ftmsService["characteristics"][7]["name"] == "Fitness Machine Control Point");
    assert(ftmsService["characteristics"][7]["properties"] == "write/indicate");
    assert(document["ftmsOutput"]["services"][1]["uuid"] == "1818");
    assert(document["ftmsOutput"]["services"][1]["characteristics"][0]["name"] == "Cycling Power Measurement");
    assert(document["ftmsOutput"]["clientAddress"].isNull());
    view.ftmsOutput.profile = MachineProfile::Rower;
    view.ftmsOutput.client = true;
    view.ftmsOutput.clientAddress = "aa:bb:cc:00:11:22";
    view.ftmsOutput.clientRandomAddress = true;
    document = parse(web::statusJson(view, rig.network));
    assert(document["ftmsOutput"]["services"][0]["characteristics"][1]["uuid"] == "2ad1");
    assert(document["ftmsOutput"]["services"][0]["characteristics"][1]["name"] == "Rower Data");
    assert(document["ftmsOutput"]["clientAddress"] == "aa:bb:cc:00:11:22");
    assert(document["ftmsOutput"]["clientAddressType"] == "random");
}

void testWifiPolicy() {
    assert(softApSsid({0x24, 0x6F, 0x28, 0x01, 0xAB, 0x0C}) == "SmartFitness-AB0C");
    WifiPolicy policy;
    assert(policy.begin(false, 0) == WifiMode::Ap);
    assert(policy.update(false, 0, 100000) == WifiMode::Ap);

    assert(policy.begin(true, 0) == WifiMode::Sta);
    assert(policy.update(false, 0, 19999) == WifiMode::Sta);
    assert(policy.update(false, 0, 20000) == WifiMode::ApSta);  // fallback AP
    assert(policy.update(true, 1, 30000) == WifiMode::ApSta);
    assert(policy.update(true, 1, 200000) == WifiMode::ApSta);  // AP still in use
    assert(policy.update(true, 0, 200000) == WifiMode::Sta);    // held long enough, unused
    // Link loss: reconnect window before falling back again.
    assert(policy.update(false, 0, 210000) == WifiMode::Sta);
    assert(policy.update(false, 0, 229999) == WifiMode::Sta);
    assert(policy.update(false, 0, 230000) == WifiMode::ApSta);
    assert(std::string(wifiModeName(WifiMode::ApSta)) == "ap+sta");
}

void testWifiScan() {
    WifiScan scan;
    auto document = parse(web::wifiScanJson(scan));
    assert(document["type"] == "wifi-scan");
    assert(document["scanning"] == false);
    assert(document["networks"].as<JsonArrayConst>().size() == 0);

    assert(!WifiScan::singlePassFor(false, 0));
    assert(WifiScan::singlePassFor(true, 0));
    assert(WifiScan::singlePassFor(false, 1));  // fresh board: AP only, browser connected to it
    assert(WifiScan::singlePassFor(true, 2));

    assert(scan.start(1000));
    assert(!scan.start(2000));  // already running
    assert(scan.windowOpen(1000 + WifiScan::kDurationMs - 1));
    assert(!scan.windowOpen(1000 + WifiScan::kDurationMs));
    scan.add({"Home", -70, true});
    scan.add({"Cafe", -50, false});
    scan.add({"", -30, false});                     // hidden network
    scan.add({std::string(33, 'x'), -30, false});   // invalid SSID length
    scan.add({"Home", -80, false});                 // weaker duplicate ignored
    scan.add({"Home", -40, true});                  // stronger duplicate replaces
    document = parse(web::wifiScanJson(scan));
    assert(document["scanning"] == true);
    JsonArrayConst networks = document["networks"].as<JsonArrayConst>();
    assert(networks.size() == 2);
    assert(networks[0]["ssid"] == "Home" && networks[0]["rssi"] == -40 && networks[0]["secure"] == true);
    assert(networks[1]["ssid"] == "Cafe" && networks[1]["secure"] == false);

    for (int index = 0; index < 40; ++index) scan.add({"net" + std::to_string(index), -90 + index, true});
    assert(scan.networks().size() == WifiScan::kMaxNetworks);
    assert(scan.networks().front().ssid == "Home");
    assert(scan.networks().back().rssi >= -90 + 40 - static_cast<int>(WifiScan::kMaxNetworks));
    scan.finish();
    assert(!scan.scanning() && !scan.windowOpen(1001));
    assert(scan.start(50000) && scan.networks().empty());  // a new window clears old results
    assert(scan.channel() == 1);
    for (unsigned channel = 1; channel < WifiScan::kChannels; ++channel) {
        assert(!scan.channelCompleted(channel == 6 ? 2 : 0));  // one channel at a time
        assert(scan.channel() == channel + 1);
    }
    assert(scan.channelCompleted(1));  // channel 13 completes the sweep
    assert(scan.channel() == 1 && scan.lastSweepFound() == 3);
    assert(scan.windowOpen(50001));  // repeated sweeps until the window ends
    assert(!scan.channelCompleted(0));
    scan.finish();

    // Station connected or AP clients: one sweep only, the web clients keep their connection.
    assert(scan.start(60000, true));
    assert(scan.channel() == 1 && scan.lastSweepFound() == 0);  // channel and counts do not stick
    scan.add({"Home", -60, true});
    for (unsigned channel = 1; channel < WifiScan::kChannels; ++channel) {
        scan.channelCompleted(channel == 1 ? 1 : 0);
        assert(scan.windowOpen(60001));  // a single channel does not close the window
    }
    assert(scan.channelCompleted(0));
    assert(!scan.windowOpen(60001) && scan.scanning());
    assert(scan.lastSweepFound() == 1 && scan.networks().size() == 1);
    scan.finish();
    assert(scan.start(70000, true));  // an empty sweep also closes a single-sweep window
    for (unsigned channel = 1; channel <= WifiScan::kChannels; ++channel) scan.channelCompleted(0);
    assert(!scan.windowOpen(70001) && scan.lastSweepFound() == 0);
    scan.finish();
    assert(scan.start(80000) && scan.windowOpen(80000));  // single-sweep state does not stick
    for (unsigned channel = 1; channel <= WifiScan::kChannels; ++channel) scan.channelCompleted(1);
    assert(scan.windowOpen(80001));
    scan.finish();

    ApiExchange api;
    assert(api.snapshot(ApiExchange::Snapshot::WifiScan) == "{}");
    api.publish(ApiExchange::Snapshot::WifiScan, web::wifiScanJson(scan));
    assert(parse(api.snapshot(ApiExchange::Snapshot::WifiScan))["type"] == "wifi-scan");
}

void testRequestProtection() {
    const auto policy = [](const std::string& type, const std::string& origin, bool present = true) {
        return web::postRequestStatus(type, present, origin, "192.168.1.12", "192.168.4.1");
    };
    assert(policy("application/json", "", false) == 200);
    for (const auto* origin : {"https://smartfitness.local", "https://smartfitness.local:443",
                              "https://192.168.1.12", "https://192.168.4.1"})
        assert(policy(" Application/JSON; charset=utf-8", origin) == 200);
    for (const auto* origin : {"", "null", "http://smartfitness.local", "http://smartfitness.local:80",
                              "http://192.168.4.1", "https://smartfitness.local.evil",
                              "https://smartfitness.local@evil", "https://smartfitness.local:8443",
                              "https://smartfitness.local/", "https://192.168.1.13", "https://0.0.0.0"})
        assert(policy("application/json", origin) == 403);
    for (const auto* type : {"", "text/plain", "application/x-www-form-urlencoded", "multipart/form-data",
                            "application/jsonp"})
        assert(policy(type, "", false) == 415);
    assert(web::postRequestStatus("application/json", false, "", "", "", true) == 400);

    // HTTPS switched off: only plain-HTTP origins are trusted.
    const auto plain = [](const std::string& origin) {
        return web::postRequestStatus("application/json", true, origin, "192.168.1.12", "192.168.4.1", false, false);
    };
    for (const auto* origin : {"http://smartfitness.local", "http://smartfitness.local:80", "http://192.168.1.12",
                              "http://192.168.4.1"})
        assert(plain(origin) == 200);
    for (const auto* origin : {"https://smartfitness.local", "https://192.168.4.1", "http://smartfitness.local:443",
                              "http://smartfitness.local:8080", "http://192.168.1.13", "null"})
        assert(plain(origin) == 403);

    assert(!web::canBroadcast(0, true));
    assert(!web::canBroadcast(1, false));
    assert(web::canBroadcast(2, true));
}

void testHttpsRedirect() {
    const auto redirect = [](const std::string& host, const std::string& uri, const std::string& sta = "192.168.1.12",
                             const std::string& ap = "192.168.4.1") {
        return web::httpsRedirect(host, uri, sta, ap);
    };
    assert(web::hostName("192.168.4.1:80") == "192.168.4.1");
    assert(web::ownHost("smartfitness.local:80", "", "192.168.4.1"));
    assert(!web::ownHost("0.0.0.0", "0.0.0.0", ""));
    assert(redirect("smartfitness.local", "/") == "https://smartfitness.local/");
    assert(redirect("192.168.1.12:80", "/api/status?x=1") == "https://192.168.1.12/api/status?x=1");
    assert(redirect("192.168.4.1", "/generate_204") == "https://192.168.4.1/generate_204");
    // Captive-portal probes for foreign hosts and odd paths land on the UI root.
    assert(redirect("connectivitycheck.gstatic.com", "/generate_204") == "https://192.168.4.1/");
    assert(redirect("", "/") == "https://192.168.4.1/");
    assert(redirect("evil.example", "/", "192.168.1.12", "0.0.0.0") == "https://192.168.1.12/");
    assert(redirect("smartfitness.local", "//evil.example/") == "https://smartfitness.local/");
    assert(redirect("smartfitness.local", "/a\r\nSet-Cookie: x") == "https://smartfitness.local/");
    assert(redirect("smartfitness.local", "") == "https://smartfitness.local/");

    assert(std::string(web::statusLine(202)) == "202 Accepted");
    assert(std::string(web::statusLine(415)) == "415 Unsupported Media Type");
    assert(std::string(web::statusLine(418)) == "500 Internal Server Error");
}

void testBodyReceipt() {
    std::array<char, ApiExchange::kMaxBodySize + 1> bytes{};
    web::BodyReceipt body{4, 0, false};
    body.append(bytes.data(), "{\"", 2, 0, 4);
    assert(web::bodyStatus(&body, 4, false) == 400);
    body.append(bytes.data(), "\"}", 2, 2, 4);
    assert(web::bodyStatus(&body, 4, false) == 200);
    assert(bytes[4] == '\0');
    assert(web::bodyStatus(nullptr, 4, true) == 500);
    assert(web::bodyStatus(nullptr, 0, true) == 500);  // Never execute a bodyless reset on allocation failure.
    assert(web::bodyStatus(nullptr, 4, false) == 400);
    assert(web::bodyStatus(nullptr, 0, false) == 200);
    assert(web::bodyStatus(&body, 3, false) == 400);
    for (const auto index : {std::size_t(0), std::size_t(3), std::numeric_limits<std::size_t>::max()}) {
        body = {4, 2, false};
        body.append(bytes.data(), "ab", 2, index, 4);
        assert(web::bodyStatus(&body, 4, false) == 400);  // Overlap, gap, overflow.
    }
    body = {4, 0, false};
    body.append(bytes.data(), "abcd", 4, 0, 5);
    assert(body.invalid);  // Changing total.
    body = {4, 0, false};
    body.append(bytes.data(), "abcd", std::numeric_limits<std::size_t>::max(), 0, 4);
    assert(body.invalid);
    body = {4, 0, false};
    body.append(bytes.data(), "a\0bc", 4, 0, 4);
    assert(body.invalid);
    body = {ApiExchange::kMaxBodySize, 0, false};
    const std::string full(ApiExchange::kMaxBodySize, ' ');
    body.append(bytes.data(), full.data(), full.size(), 0, full.size());
    assert(web::bodyStatus(&body, full.size(), false) == 200);
    assert(bytes.back() == '\0');
    body.append(bytes.data(), "x", 1, full.size(), full.size());
    assert(body.invalid);
}

std::vector<std::uint8_t> dnsQuery(const std::string& name, std::uint16_t type = 1, std::uint16_t id = 0x1234) {
    std::vector<std::uint8_t> query{static_cast<std::uint8_t>(id >> 8), static_cast<std::uint8_t>(id), 0x01, 0x00,
                                    0, 1, 0, 0, 0, 0, 0, 0};
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t dot = std::min(name.find('.', start), name.size());
        query.push_back(static_cast<std::uint8_t>(dot - start));
        query.insert(query.end(), name.begin() + start, name.begin() + dot);
        start = dot + 1;
    }
    query.push_back(0);
    query.push_back(static_cast<std::uint8_t>(type >> 8));
    query.push_back(static_cast<std::uint8_t>(type));
    query.push_back(0);
    query.push_back(1);
    return query;
}

void testCaptiveDns() {
    web::CaptiveDns dns;
    dns.hostname = "smartfitness";
    dns.address = {192, 168, 4, 1};

    // HTTPS off: classic captive portal, every name resolves.
    dns.answerAll = true;
    assert(dns.resolves("api.example.com") && dns.resolves("smartfitness.local"));

    // HTTPS on: only the bridge and OS connectivity probes resolve.
    dns.answerAll = false;
    assert(dns.resolves("smartfitness") && dns.resolves("SmartFitness.Local.") &&
           dns.resolves("connectivitycheck.gstatic.com") && dns.resolves("captive.apple.com") &&
           dns.resolves("www.msftconnecttest.com") && dns.resolves("detectportal.firefox.com"));
    assert(!dns.resolves("www.google.com") && !dns.resolves("mtalk.google.com") && !dns.resolves("") &&
           !dns.resolves("evil-smartfitness.local") && !dns.resolves("captive.apple.com.evil"));

    std::vector<std::uint8_t> reply;
    auto query = dnsQuery("CoNnEcTiViTyChEcK.gstatic.com");
    assert(dns.reply(query.data(), query.size(), reply));
    assert(reply.size() == query.size() + 16);
    assert(reply[0] == 0x12 && reply[1] == 0x34 && reply[2] == 0x85 && reply[3] == 0x00);
    assert(reply[5] == 1 && reply[7] == 1 && reply[9] == 0 && reply[11] == 0);
    assert(std::equal(query.begin() + 12, query.end(), reply.begin() + 12));  // question echoed (0x20 case)
    const std::vector<std::uint8_t> answer(reply.end() - 16, reply.end());
    assert((answer == std::vector<std::uint8_t>{0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1}));

    // Foreign names: NXDOMAIN without answer, so no TLS connection reaches the bridge.
    query = dnsQuery("graph.facebook.com", 1, 0xbeef);
    assert(dns.reply(query.data(), query.size(), reply));
    assert(reply.size() == query.size() && reply[0] == 0xbe && reply[1] == 0xef);
    assert(reply[3] == 3 && reply[7] == 0);
    dns.answerAll = true;
    assert(dns.reply(query.data(), query.size(), reply) && reply[3] == 0 && reply[7] == 1);
    dns.answerAll = false;

    // Known name, AAAA: empty NOERROR reply.
    query = dnsQuery("smartfitness.local", 28);
    assert(dns.reply(query.data(), query.size(), reply) && reply[3] == 0 && reply[7] == 0 &&
           reply.size() == query.size());

    // EDNS additional record is accepted and not echoed.
    query = dnsQuery("smartfitness");
    query[11] = 1;
    const std::size_t questionEnd = query.size();
    query.insert(query.end(), {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0});
    assert(dns.reply(query.data(), query.size(), reply) && reply.size() == questionEnd + 16 && reply[11] == 0);

    // Malformed or non-query packets are dropped.
    query = dnsQuery("smartfitness");
    assert(!dns.reply(query.data(), 12, reply) && reply.empty());
    assert(!dns.reply(nullptr, 0, reply));
    auto bad = query;
    bad[2] |= 0x80;  // response
    assert(!dns.reply(bad.data(), bad.size(), reply));
    bad = query;
    bad[2] |= 0x28;  // opcode 5 (update)
    assert(!dns.reply(bad.data(), bad.size(), reply));
    bad = query;
    bad[5] = 2;  // two questions
    assert(!dns.reply(bad.data(), bad.size(), reply));
    bad = query;
    bad[12] = 0xc0;  // compression pointer in the question
    assert(!dns.reply(bad.data(), bad.size(), reply));
    bad = query;
    bad.resize(bad.size() - 2);  // truncated QCLASS
    assert(!dns.reply(bad.data(), bad.size(), reply));
}


void testFirmwareVersions() {
    namespace fw = web::firmware;
    const auto order = [](const char* a, const char* b) {
        int result = 99;
        assert(fw::compareVersions(a, b, result));
        return result;
    };
    assert(order("0.1.0", "v0.1.0") == 0);
    assert(order("v0.2.0", "0.1.9") == 1);
    assert(order("0.10.0", "0.9.0") == 1);
    assert(order("1.0.0", "1.0.1") == -1);
    assert(order("1.0.0-rc.1", "1.0.0") == -1);
    assert(order("1.0.0-alpha", "1.0.0-alpha.1") == -1);
    assert(order("1.0.0-alpha.2", "1.0.0-alpha.10") == -1);
    assert(order("1.0.0-2", "1.0.0-beta") == -1);
    assert(order("1.0.0+abc", "1.0.0") == 0);
    int result = 0;
    for (const auto* bad : {"", "v", "1", "1.2", "1.2.3.4", "ci-abc1234", "1.x.0", "1.2.3-", "1.2.3-a..b", "01234567890.0.0"})
        assert(!fw::compareVersions(bad, "1.0.0", result));
    assert(fw::assetName("v0.2.0", false) == "smartfitness-bridge-v0.2.0-esp32s3dev.bin");
    assert(fw::assetName("v0.2.0", true) == "smartfitness-bridge-v0.2.0-esp32s3dev-debug.bin");
}

void testFirmwareRelease() {
    namespace fw = web::firmware;
    const std::string json = R"({"url":"x","tag_name":"v0.2.0","html_url":"https://github.com/r/releases/tag/v0.2.0",
        "draft":false,"prerelease":false,"published_at":"2025-01-02T03:04:05Z","author":{"login":"a"},"body":"notes",
        "assets":[{"name":"smartfitness-bridge-v0.2.0-esp32s3dev.zip","browser_download_url":"https://x/a.zip","size":5},
                  {"name":"smartfitness-bridge-v0.2.0-esp32s3dev-debug.bin","browser_download_url":"https://x/d.bin","size":7},
                  {"name":"smartfitness-bridge-v0.2.0-esp32s3dev.bin","browser_download_url":"https://x/r.bin","size":1234567}]})";
    fw::Release release;
    std::string error;
    assert(fw::parseLatestRelease(json, false, release, error));
    assert(release.tag == "v0.2.0" && release.publishedAt == "2025-01-02T03:04:05Z");
    assert(release.assetUrl == "https://x/r.bin" && release.assetSize == 1234567);
    assert(fw::parseLatestRelease(json, true, release, error));
    assert(release.assetUrl == "https://x/d.bin" && release.assetSize == 7);

    // v0.1.0 only published zip archives: the release is shown, but cannot be installed online.
    assert(fw::parseLatestRelease(R"({"tag_name":"v0.1.0","assets":[{"name":"smartfitness-bridge-v0.1.0-esp32s3dev.zip"}]})",
                                  false, release, error));
    assert(release.tag == "v0.1.0" && release.assetUrl.empty());
    // Only HTTPS download URLs are accepted.
    assert(fw::parseLatestRelease(R"({"tag_name":"v1.0.0","assets":[{"name":"smartfitness-bridge-v1.0.0-esp32s3dev.bin",
        "browser_download_url":"http://x/r.bin"}]})", false, release, error));
    assert(release.assetUrl.empty());
    for (const auto* bad : {"", "[]", "{\"message\":\"Not Found\"}", "{\"tag_name\":\"nightly\"}",
                            "{\"tag_name\":\"v1.0.0\",\"prerelease\":true}", "{\"tag_name\":\"v1.0.0\",\"draft\":true}"}) {
        error.clear();
        assert(!fw::parseLatestRelease(bad, false, release, error));
        assert(!error.empty());
    }
}

void testFirmwareMarker() {
    namespace fw = web::firmware;
    const auto scan = [](const std::string& image, std::size_t piece) {
        fw::MarkerScanner scanner;
        for (std::size_t offset = 0; offset < image.size(); offset += piece) {
            const std::size_t length = std::min(piece, image.size() - offset);
            scanner.feed(reinterpret_cast<const std::uint8_t*>(image.data() + offset), length);
        }
        return scanner;
    };
    const std::string image = std::string("\xe9\x05SSFB-FSFB-FW|\0SFB-FW|web\0SFB-FW|a|b|c\0SFB-FW|web|0.3.0\0SFB-FW|hmi|9.9.9\0", 81);
    for (const std::size_t piece : {std::size_t(1), std::size_t(3), std::size_t(7), image.size()}) {
        const auto scanner = scan(image, piece);
        assert(scanner.found());
        assert(scanner.variant() == "web" && scanner.version() == "0.3.0");
    }
    std::string error;
    assert(fw::acceptImage(scan(image, 5), error));
    assert(!fw::acceptImage(scan(std::string("SFB-FW|hmi|1.0.0\0", 17), 4), error));
    assert(error.find("hmi") != std::string::npos);
    assert(!fw::acceptImage(scan("no marker here", 4), error));
    assert(!scan(std::string("SFB-FW|web|1.0\n0\0", 17), 1).found());  // control characters
    assert(!scan("SFB-FW|web|" + std::string(fw::MarkerScanner::kMaxPayload, '1') + '\0', 9).found());
    assert(!scan("SFB-FW|web|1.0.0", 4).found());  // unterminated
}

void testFirmwareJson() {
    namespace fw = web::firmware;
    fw::FirmwareView view;
    view.version = "0.3.0";
    view.running = {"app0", "pending-verify", "0.3.0", "web", true};
    view.other = {"app1", "aborted", "0.4.0", "web", true};
    view.pendingVerify = true;
    view.verifyRemainingMs = 1500;
    view.rolledBack = true;
    auto document = parse(fw::firmwareJson(view));
    assert(document["type"] == "firmware" && document["build"] == "release");
    assert(document["repository"] == "hubwerk/smartfitness-bridge");
    assert(document["running"]["slot"] == "app0" && document["other"]["version"] == "0.4.0");
    assert(document["verifyRemainingMs"] == 1500 && document["rolledBack"] == true);
    assert(document["online"]["state"] == "idle" && document["online"]["latest"].isNull());
    assert(document["update"]["state"] == "idle" && document["update"]["source"].isNull());

    view.online = fw::OnlineState::Ok;
    view.release = {"v0.4.0", "https://github.com/r", "2025-01-02T03:04:05Z", "https://x/r.bin", 1234};
    view.update = fw::UpdateState::Downloading;
    view.updateSource = "online";
    view.received = 100;
    view.total = 1234;
    document = parse(fw::firmwareJson(view));
    assert(document["online"]["latest"] == "v0.4.0" && document["online"]["newer"] == true);
    assert(document["online"]["assetAvailable"] == true && document["online"]["assetSize"] == 1234);
    assert(document["online"]["asset"] == "smartfitness-bridge-v0.4.0-esp32s3dev.bin");
    assert(document["update"]["state"] == "downloading" && document["update"]["received"] == 100);

    view.release.tag = "v0.3.0";
    view.release.assetUrl.clear();
    assert(parse(fw::firmwareJson(view))["online"]["newer"] == false);
    assert(parse(fw::firmwareJson(view))["online"]["assetAvailable"] == false);
    view.version = "ci-abc1234";
    assert(parse(fw::firmwareJson(view))["online"]["newer"] == true);
    view.online = fw::OnlineState::Error;
    view.onlineMessage = "offline";
    document = parse(fw::firmwareJson(view));
    assert(document["online"]["message"] == "offline" && document["online"]["latest"].isNull());
}

void testUploadRequest() {
    const auto policy = [](const std::string& type, std::size_t length, const std::string& origin = "",
                           bool chunked = false) {
        return web::uploadRequestStatus(type, !origin.empty(), origin, "192.168.1.12", "192.168.4.1", chunked, length,
                                        1000);
    };
    assert(policy("application/octet-stream", 1000) == 200);
    assert(policy(" Application/Octet-Stream ", 1, "https://smartfitness.local") == 200);
    assert(policy("application/octet-stream", 10, "https://evil.example") == 403);
    for (const auto* type : {"application/json", "multipart/form-data", "text/plain", ""})
        assert(policy(type, 10) == 415);
    assert(policy("application/octet-stream", 0) == 400);
    assert(policy("application/octet-stream", 10, "", true) == 400);
    assert(policy("application/octet-stream", 1001) == 413);
    assert(std::string(web::statusLine(409)) == "409 Conflict");
}
}  // namespace

void runWebTests() {
    testAntUsbRecovery();
    testConsoleParsing();
    testConsoleBlePairing();
    testPairOverrideAndExclusion();
    testWifiCommands();
    testOutputProfiles();
    testApiParsing();
    testApiExchange();
    testApiExchangeThreads();
    testApiBleQueueRejections();
    testJsonViews();
    testWifiPolicy();
    testWifiScan();
    testRequestProtection();
    testBodyReceipt();
    testHttpsRedirect();
    testCaptiveDns();
    testFirmwareVersions();
    testFirmwareRelease();
    testFirmwareMarker();
    testFirmwareJson();
    testUploadRequest();
}
