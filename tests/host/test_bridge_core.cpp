#include "bridge/bridge_core.hpp"
#include "bridge/output_protocol.hpp"
#include "bt_device_adapter.h"
#include "ant_output.h"
#include "ftms_output.h"
#include "config_store.h"
#include "bridge_controller.h"
#include "fake_ant.hpp"

#include <cassert>
#include <cmath>

using namespace smartfitness;

namespace {

class FakeAdapter final : public TrainerControlAdapter {
public:
    bool accept = true;
    unsigned int calls = 0;
    ControlRequest lastRequest{};

    bool apply(const ControlRequest& request) override {
        ++calls;
        lastRequest = request;
        return accept;
    }
};

class RuntimeAdapter final : public BtDeviceAdapter {
public:
    bool connected = false;
    bool trainer = false;
    bool disconnectOnApply = false;
    bool accept = true;
    unsigned int calls = 0;
    TrainerCapabilities supported;
    MachineProfile machine = MachineProfile::IndoorBike;

    void begin() override {}
    void loop() override {}
    bool scanAndConnect() override { connected = true; return true; }
    void disconnect() override { connected = false; }
    bool isConnected() const override { return connected; }
    bool trainerDetected() const override { return trainer; }
    TrainerCapabilities capabilities() const override { return supported; }
    MachineProfile profile() const override { return machine; }
    FitnessTelemetry telemetry() const override {
        FitnessTelemetry value;
        value.connected = connected;
        value.trainerDetected = trainer;
        value.power = 180;
        return value;
    }
    bool apply(const ControlRequest&) override {
        ++calls;
        if (disconnectOnApply) connected = false;
        return accept;
    }
    void emit(const FitnessTelemetry& value) { emitTelemetry(value); }
};

void testCapabilitiesAndSamples() {
    TrainerState state;
    state.capabilities.setMetric(Metric::Power, true);
    state.capabilities.setMetric(Metric::HeartRate, true);
    state.capabilities.setControl(Control::Incline, true);
    state.setSample(Metric::Power, 175.0F);
    state.setSample(Metric::HeartRate, 142.0F);

    assert(state.capabilities.supports(Metric::Power));
    assert(!state.capabilities.supports(Metric::Speed));
    assert(state.capabilities.supports(Control::Incline));
    assert(!state.capabilities.supports(Control::Resistance));
    assert(state.sample(Metric::Power).valid);
    assert(state.sample(Metric::Power).value == 175.0F);
    state.capabilities.setMetric(static_cast<Metric>(255), true);
    state.setSample(static_cast<Metric>(255), 99.0F);
    assert(!state.capabilities.supports(static_cast<Metric>(255)));
    assert(!state.sample(static_cast<Metric>(255)).valid);
}

void testOutputProtocolNames() {
    OutputProtocol protocol = OutputProtocol::Off;
    for (std::uint8_t index = 0; index < kOutputProtocolCount; ++index) {
        const auto candidate = static_cast<OutputProtocol>(index);
        assert(parseOutputProtocol(outputProtocolName(candidate), protocol) && protocol == candidate);
    }
    assert(std::string(outputProtocolName(OutputProtocol::BleFtms)) == "ble-ftms");
    assert(std::string(outputProtocolName(OutputProtocol::AntFec)) == "ant-fec");
    assert(std::string(outputProtocolName(OutputProtocol::Both)) == "both");
    assert(std::string(outputProtocolLabel(OutputProtocol::AntFec)) == "ANT+ FE-C");
    assert(std::string(outputProtocolLabel(OutputProtocol::BleFtms)) == "BLE FTMS");
    assert(std::string(outputProtocolLabel(OutputProtocol::Both)) == "BLE FTMS + ANT+ FE-C");
    assert(std::string(outputProtocolLabel(OutputProtocol::Off)) == "Off");
    assert(outputUsesBle(OutputProtocol::BleFtms) && outputUsesBle(OutputProtocol::Both) && !outputUsesBle(OutputProtocol::AntFec));
    assert(outputUsesAnt(OutputProtocol::AntFec) && outputUsesAnt(OutputProtocol::Both) && !outputUsesAnt(OutputProtocol::BleFtms));
    assert(!parseOutputProtocol("ant", protocol) && !parseOutputProtocol("", protocol));
}

void testControlGating() {
    FakeAdapter adapter;
    BridgeCore bridge(&adapter);
    TrainerState state;
    state.connected = true;
    state.trainerDetected = true;
    state.capabilities.setControl(Control::Speed, true);
    state.capabilities.setControl(Control::Incline, true);
    state.capabilities.setControl(Control::Resistance, true);
    bridge.setTrainerState(state);

    assert(bridge.routeControl({Control::Speed, 5.0F}) == ControlResult::Applied);
    assert(adapter.calls == 1);
    assert(adapter.lastRequest.value == 5.0F);
    assert(bridge.routeControl({Control::Speed, -1.0F}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({Control::Speed, INFINITY}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({Control::Incline, 25.1F}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({Control::Resistance, 101.0F}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({Control::Count, 0.0F}) == ControlResult::Unsupported);
    assert(adapter.calls == 1);

    adapter.accept = false;
    assert(bridge.routeControl({Control::Speed, 0.0F}) == ControlResult::AdapterRejected);
    assert(adapter.calls == 2);
}

void testDisconnectedAndMissingAdapter() {
    FakeAdapter adapter;
    BridgeCore bridge(&adapter);
    TrainerState state;
    state.capabilities.setControl(Control::Speed, true);
    bridge.setTrainerState(state);
    assert(bridge.routeControl({Control::Speed, 2.0F}) == ControlResult::Disconnected);

    state.connected = true;
    state.trainerDetected = true;
    state.capabilities.setControl(Control::Speed, false);
    bridge.setTrainerState(state);
    assert(bridge.routeControl({Control::Speed, 2.0F}) == ControlResult::Unsupported);

    state.capabilities.setControl(Control::Speed, true);
    bridge.setTrainerState(state);
    bridge.setAdapter(nullptr);
    assert(bridge.routeControl({Control::Speed, 2.0F}) == ControlResult::NoAdapter);
}

void testRuntimeRouting() {
    SimulatedDeviceAdapter adapter;
    AntOutput ant;
    FtmsOutput ftms;
    BridgeCore bridge;
    bridge.attach(adapter, ant, ftms);
    bridge.begin();
    assert(bridge.state() == RuntimeState::Disconnected);
    assert(!ant.telemetry().connected);
    assert(bridge.scanAndConnect());
    bridge.loop();
    assert(bridge.state() == RuntimeState::ControlReady);
    assert(ant.telemetry().power == 150);
    assert(ftms.telemetry().cadence == 80);
    assert(bridge.trainerState().sample(Metric::Power).valid);

    assert(ftms.requestControl({Control::Power, 220}) == ControlResult::Applied);
    bridge.loop();
    assert(bridge.hasControlTarget());
    assert(ant.controlTarget().value == 220);
    assert(ftms.controlTarget().control == Control::Power);
    assert(ant.telemetry().power == 220);
    assert(ant.requestControl({Control::Power, NAN}) == ControlResult::InvalidValue);
    assert(bridge.controlTarget().value == 220);

    assert(bridge.scanAndConnect());
    bridge.loop();
    assert(!bridge.hasControlTarget() && !ant.hasControlTarget() && !ftms.hasControlTarget());
    assert(ant.telemetry().power == 150 && !ftms.telemetry().targetPower);
    assert(ftms.requestControl({Control::Power, 220}) == ControlResult::Applied);
    bridge.loop();

    adapter.setTrainer(false);
    bridge.loop();
    assert(bridge.state() == RuntimeState::Connected);
    assert(!bridge.canControl());
    assert(!ant.hasControlTarget() && !ftms.hasControlTarget());
    assert(ftms.requestControl({Control::Power, 300}) == ControlResult::NotTrainer);
    assert(ant.telemetry().power == 220);

    adapter.setTrainer(true);
    assert(bridge.routeControl({Control::Power, 100}) == ControlResult::Applied);
    adapter.disconnect();
    assert(bridge.routeControl({Control::Power, 200}) == ControlResult::Disconnected);
    bridge.loop();
    assert(bridge.state() == RuntimeState::Disconnected);
    assert(!bridge.hasControlTarget() && !ant.hasControlTarget());
    assert(!ftms.telemetry().connected && !ftms.telemetry().power);
    assert(!bridge.trainerState().sample(Metric::Power).valid);
}

void testStatesAndBoundaries() {
    FakeAdapter adapter;
    BridgeCore bridge(&adapter);
    TrainerState state;
    state.connected = true;
    state.capabilities.setControl(Control::Power, true);
    bridge.setTrainerState(state);
    assert(bridge.routeControl({Control::Power, 100}) == ControlResult::NotTrainer);
    assert(adapter.calls == 0);
    state.trainerDetected = true;
    state.capabilities.controls = 0;
    bridge.setTrainerState(state);
    assert(bridge.state() == RuntimeState::Trainer);
    state.capabilities.setControl(Control::Power, true);
    bridge.setTrainerState(state);
    assert(bridge.routeControl({Control::Power, 0}) == ControlResult::Applied);
    assert(bridge.routeControl({Control::Power, 2000}) == ControlResult::Applied);
    assert(bridge.routeControl({Control::Power, 2001}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({Control::Power, -1}) == ControlResult::InvalidValue);
    assert(bridge.routeControl({static_cast<Control>(255), 1}) == ControlResult::Unsupported);
    adapter.accept = false;
    assert(bridge.routeControl({Control::Power, 150}) == ControlResult::AdapterRejected);
    assert(bridge.controlTarget().value == 2000);
}

void testConsoleAndConfig() {
    SimulatedDeviceAdapter adapter;
    AntOutput ant;
    FtmsOutput ftms;
    ConfigStore config;
    BridgeCore bridge;
    BridgeController ui(bridge, config, adapter, ant, ftms);
    config.begin();
    bridge.attach(adapter, ant, ftms);
    bridge.begin();
    ui.begin();
    assert(ui.handleCommand("power 100") == "control: disconnected");
    assert(ui.handleCommand("scan").find("simulation connected") == 0);
    assert(config.hasPairedDevice());
    assert(ui.handleCommand("power 175") == "control: applied");
    assert(ui.handleCommand("power nan") == "control: invalid value");
    assert(ui.handleCommand("power 1garbage") == "invalid value");
    assert(ui.handleCommand(std::string("power 1\0garbage", 15)) == "invalid value");
    assert(ui.handleCommand("power ") == "invalid value");
    assert(ui.handleCommand("trainer maybe") == "expected on or off");
    assert(ui.handleCommand(std::string(97, 'a')) == "command too long");
    // Without an ANT radio, ANT+ FE-C and dual output cannot be selected.
    assert(ui.handleCommand("output ant-fec") == "ANT+ FE-C needs an ANT+ USB stick (web variant, USB-OTG port)");
    assert(ui.handleCommand("output both") == "ANT+ FE-C needs an ANT+ USB stick (web variant, USB-OTG port)");
    assert(ui.handleCommand("output ant") == "output must be off, ble-ftms, ant-fec or both");
    assert(!ant.enabled() && ftms.enabled());
    assert(config.config().outputProtocol == OutputProtocol::BleFtms);
    FakeAntTransport fakeAnt;
    ant.setTransport(&fakeAnt);
    const auto bothStatus = ui.handleCommand("output both");
    assert(config.config().outputProtocol == OutputProtocol::Both);
    assert(ftms.enabled() && ant.enabled());
    assert(bothStatus.find("output=both") != std::string::npos);
    assert(bothStatus.find("ant(link=") != std::string::npos);
    ant.setTransport(nullptr);
    ui.handleCommand("output ble-ftms");
    ui.handleCommand("output off");
    assert(!ant.enabled() && !ftms.enabled());
    assert(!ftms.hasControlTarget());
    assert(ftms.requestControl({Control::Power, 150}) == ControlResult::NoAdapter);
    assert(adapter.telemetry().targetPower == 175);
    assert(ui.status().find("output=off") != std::string::npos);
    ui.handleCommand("output ble-ftms");
    assert(ftms.telemetry().power == 175);
    assert(ftms.hasControlTarget() && ftms.controlTarget().value == 175);
    assert(!ant.enabled());
    ui.handleCommand("ftms-input on");
    ui.handleCommand("output off");
    assert(config.config().ftmsInput && config.config().outputProtocol == OutputProtocol::Off);
    assert(!ftms.enabled());
    ui.handleCommand("save");
    ui.handleCommand("unpair");
    ui.handleCommand("trainer off");
    ui.handleCommand("ftms-input off");
    assert(!config.hasPairedDevice());
    ui.handleCommand("load");
    assert(!config.hasPairedDevice());  // unpair is persisted immediately
    assert(config.config().simulatedTrainer);
    assert(config.config().ftmsInput && config.config().outputProtocol == OutputProtocol::Off);
    assert(bridge.state() == RuntimeState::Disconnected);
    ui.handleCommand("scan");
    ui.handleCommand("trainer off");
    assert(ui.handleCommand("incline 5") == "control: not a trainer");
    assert(ui.status().find("connected/read-only") != std::string::npos);

    ConfigStore freshStore;
    freshStore.begin();
    assert(!freshStore.hasPairedDevice());
    assert(!freshStore.config().ftmsInput && freshStore.config().outputProtocol == OutputProtocol::BleFtms);
}

void testAuthoritativeAdapterState() {
    RuntimeAdapter adapter;
    AntOutput ant;
    FtmsOutput ftms;
    BridgeCore bridge;
    bridge.attach(adapter, ant, ftms);
    bridge.begin();
    FitnessTelemetry spoofed;
    spoofed.connected = true;
    spoofed.trainerDetected = true;
    adapter.emit(spoofed);
    assert(!bridge.telemetry().connected);
    assert(bridge.routeControl({Control::Power, 100}) == ControlResult::Disconnected);
    assert(adapter.calls == 0);

    adapter.connected = true;
    adapter.trainer = true;
    adapter.supported.setControl(Control::Power, true);
    adapter.supported.setMetric(Metric::Power, true);
    adapter.emit(adapter.telemetry());
    assert(bridge.routeControl({Control::Power, 200}) == ControlResult::Applied);
    bridge.loop();
    assert(ant.hasControlTarget());
    adapter.supported.setControl(Control::Power, false);
    adapter.supported.setMetric(Metric::Power, false);
    bridge.loop();
    assert(bridge.state() == RuntimeState::Trainer);
    assert(!bridge.trainerState().sample(Metric::Power).valid);
    assert(!bridge.hasControlTarget() && !ant.hasControlTarget() && !ftms.hasControlTarget());
    assert(bridge.routeControl({Control::Power, 200}) == ControlResult::Unsupported);

    adapter.supported.setControl(Control::Power, true);
    adapter.disconnectOnApply = true;
    assert(bridge.routeControl({Control::Power, 150}) == ControlResult::AdapterRejected);
    bridge.loop();
    assert(!bridge.hasControlTarget() && !ant.telemetry().connected);
}

void testReattachmentAndCallbackCleanup() {
    SimulatedDeviceAdapter first;
    SimulatedDeviceAdapter second(false);
    AntOutput firstAnt;
    AntOutput secondAnt;
    FtmsOutput firstFtms;
    FtmsOutput secondFtms;
    {
        BridgeCore bridge;
        bridge.attach(first, firstAnt, firstFtms);
        bridge.begin();
        bridge.scanAndConnect();
        assert(firstAnt.requestControl({Control::Power, 180}) == ControlResult::Applied);
        bridge.attach(second, secondAnt, secondFtms);
        assert(bridge.state() == RuntimeState::Disconnected);
        assert(!bridge.hasControlTarget());
        assert(firstAnt.requestControl({Control::Power, 180}) == ControlResult::NoAdapter);
        first.scanAndConnect();
        assert(bridge.state() == RuntimeState::Disconnected);
        bridge.scanAndConnect();
        bridge.loop();
        assert(bridge.state() == RuntimeState::Connected);
        assert(!secondFtms.hasControlTarget());
    }
    assert(secondAnt.requestControl({Control::Power, 180}) == ControlResult::NoAdapter);
    second.scanAndConnect();
}

void testRuntimeProfiles() {
    RuntimeAdapter adapter;
    AntOutput ant;
    FtmsOutput ftms;
    BridgeCore bridge;
    adapter.connected = true;
    adapter.trainer = true;
    adapter.machine = MachineProfile::Treadmill;
    adapter.supported.setControl(Control::Speed, true);
    bridge.attach(adapter, ant, ftms);
    bridge.begin();
    assert(bridge.trainerState().profile == MachineProfile::Treadmill);
    assert(ftms.trainerState().profile == MachineProfile::Treadmill);
    assert(bridge.routeControl({Control::Speed, 8}) == ControlResult::Applied);
    bridge.loop();
    assert(bridge.hasControlTarget());
    adapter.machine = MachineProfile::IndoorBike;
    bridge.loop();
    assert(bridge.trainerState().profile == MachineProfile::IndoorBike);
    assert(!bridge.hasControlTarget());
    assert(!ftms.hasControlTarget());
    adapter.machine = MachineProfile::Rower;
    adapter.connected = false;
    bridge.loop();
    assert(bridge.trainerState().profile == MachineProfile::Rower);
    assert(!bridge.trainerState().connected);
}

void testOptionalTreadmillTotals() {
    BridgeCore bridge;
    TrainerState state;
    state.connected = true;
    state.profile = MachineProfile::Treadmill;
    state.capabilities.setMetric(Metric::Distance, true);
    state.capabilities.setMetric(Metric::ElapsedTime, true);
    bridge.setTrainerState(state);
    FitnessTelemetry telemetry;
    telemetry.connected = true;
    // Supported but not transmitted: never reported as 0.
    bridge.setTelemetry(telemetry);
    assert(!bridge.trainerState().sample(Metric::Distance).valid);
    assert(!bridge.trainerState().sample(Metric::ElapsedTime).valid);
    telemetry.distance = 1234;
    telemetry.elapsed = 321;
    bridge.setTelemetry(telemetry);
    assert(bridge.trainerState().sample(Metric::Distance).value == 1234);
    assert(bridge.trainerState().sample(Metric::Distance).valid);
    assert(bridge.trainerState().sample(Metric::ElapsedTime).value == 321);
    assert(bridge.trainerState().sample(Metric::ElapsedTime).valid);
    telemetry.connected = false;
    bridge.setTelemetry(telemetry);
    assert(!bridge.trainerState().sample(Metric::Distance).valid);
    assert(!bridge.trainerState().sample(Metric::ElapsedTime).valid);
}

}  // namespace

void runBridgeCoreTests() {
    testCapabilitiesAndSamples();
    testOutputProtocolNames();
    testControlGating();
    testDisconnectedAndMissingAdapter();
    testRuntimeRouting();
    testStatesAndBoundaries();
    testConsoleAndConfig();
    testAuthoritativeAdapterState();
    testReattachmentAndCallbackCleanup();
    testRuntimeProfiles();
    testOptionalTreadmillTotals();
}
