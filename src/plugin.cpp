#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <devguid.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <MSIAfterburnerMonitoringSourceDesc.h>
#include "protocol.h"
#include "monitor.h"
#include "transport_policy.h"
#include "settings.h"

namespace {
class Handle {
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return value_; }
    void reset(HANDLE value = INVALID_HANDLE_VALUE) {
        if (value_ != INVALID_HANDLE_VALUE && value_ != nullptr) CloseHandle(value_);
        value_ = value;
    }
    HANDLE release() { HANDLE value = value_; value_ = INVALID_HANDLE_VALUE; return value; }
private:
    HANDLE value_;
};

struct Candidate {
    std::string id;
    std::string path;
};

std::vector<Candidate> candidates() {
    std::vector<Candidate> result;
    HDEVINFO devices = SetupDiGetClassDevsA(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return result;
    struct DeviceListGuard {
        HDEVINFO value;
        ~DeviceListGuard() { SetupDiDestroyDeviceInfoList(value); }
    } device_list_guard{devices};
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &info); ++i) {
        // Reserve two zero bytes even if a driver returns an unterminated MULTI_SZ.
        char ids[4098]{};
        if (!SetupDiGetDeviceRegistryPropertyA(devices, &info, SPDRP_HARDWAREID, nullptr,
                reinterpret_cast<BYTE*>(ids), sizeof(ids) - 2, nullptr)) continue;
        // STM32 virtual COM VID/PID is shared by other products; verify vendor/product below.
        bool match = false;
        for (const char* id = ids; *id; id += std::strlen(id) + 1)
            for (const char* part = id; *part; ++part)
                if (_strnicmp(part, "VID_0483&PID_5740", 17) == 0) match = true;
        if (!match) continue;
        HKEY key = SetupDiOpenDevRegKey(devices, &info, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (key == INVALID_HANDLE_VALUE) continue;
        char port[257]{};
        DWORD bytes = sizeof(port) - 1, type = 0;
        const auto status = RegQueryValueExA(key, "PortName", nullptr, &type,
                                            reinterpret_cast<BYTE*>(port), &bytes);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS && type == REG_SZ && _strnicmp(port, "COM", 3) == 0) {
            const std::string path = std::string("\\\\.\\") + port;
            // The instance ID distinguishes devices that reuse a COM number.
            char instance[512]{};
            const bool has_id = SetupDiGetDeviceInstanceIdA(devices, &info, instance,
                                                            sizeof(instance) - 1, nullptr) != FALSE;
            result.push_back({has_id ? std::string(instance) : path, path});
        }
    }
    return result;
}

bool request(HANDLE port, BYTE command, BYTE* response, DWORD length,
             const wireview::Cancellation& cancellation, DWORD* received = nullptr) {
    if (received) *received = 0;
    if (cancellation.requested()) return false;
    if (!PurgeComm(port, PURGE_RXCLEAR | PURGE_TXCLEAR)) return false;
    DWORD written;
    if (!WriteFile(port, &command, 1, &written, nullptr) || written != 1) return false;
    const auto deadline = GetTickCount64() + 1000;
    DWORD offset = 0;
    while (offset < length && GetTickCount64() < deadline) {
        if (cancellation.requested()) return false;
        DWORD count = 0;
        if (!ReadFile(port, response + offset, length - offset, &count, nullptr)) return false;
        offset += count;
        if (received) *received = offset;
    }
    DWORD errors = 0;
    COMSTAT status{};
    // Reject an overlong response already queued by the driver, rather than
    // accepting its prefix as a valid sensor frame.
    return offset == length && ClearCommError(port, &errors, &status)
        && errors == 0 && status.cbInQue == 0;
}

// Discard input until the line is quiet. The read timeouts make an empty read
// mean about 100 ms of silence; fail if the port errors or keeps sending.
bool drain(HANDLE port) {
    const auto deadline = GetTickCount64() + 300;
    while (GetTickCount64() < deadline) {
        BYTE discard[256];
        DWORD count = 0;
        if (!ReadFile(port, discard, sizeof(discard), &count, nullptr)) return false;
        if (count == 0) return true;
    }
    return false;
}

// Read a reply of unknown length: it ends when the line goes quiet. Returns the
// number of bytes received, or 0 on failure.
DWORD measure_reply(HANDLE port, BYTE command, BYTE* response, DWORD capacity,
                    const wireview::Cancellation& cancellation) {
    DWORD written = 0;
    if (cancellation.requested() || !PurgeComm(port, PURGE_RXCLEAR | PURGE_TXCLEAR)
        || !WriteFile(port, &command, 1, &written, nullptr) || written != 1) return 0;
    const auto deadline = GetTickCount64() + 1000;
    DWORD offset = 0;
    while (offset < capacity && GetTickCount64() < deadline) {
        if (cancellation.requested()) return 0;
        DWORD count = 0;
        if (!ReadFile(port, response + offset, capacity - offset, &count, nullptr)) return 0;
        if (count == 0 && offset != 0) return offset;
        offset += count;
    }
    return 0;
}

struct Connection {
    HANDLE port = INVALID_HANDLE_VALUE;
    const wireview::FrameLayout* layout = nullptr;
    bool has_fan = true;
};

bool identify_device(HANDLE port, wireview::Product& product,
                     const wireview::Cancellation& cancellation) {
    DWORD received = 0;
    // Bytes left over from the port's previous user can spoil the first answer.
    // Ask again only if something arrived: a silent device is not a WireView.
    return wireview::read_with_retry(
        [&] {
            BYTE identity[3]{};
            if (!request(port, 0x01, identity, sizeof(identity), cancellation, &received)) return false;
            product = wireview::identify(identity);
            return product != wireview::Product::unknown;
        },
        [&] { return received != 0 && drain(port); },
        [&] { return cancellation.requested(); });
}

const wireview::FrameLayout* select_layout(HANDLE port, wireview::Product product,
                                           const wireview::Cancellation& cancellation) {
    if (!wireview::is_wireview2(product)) return &wireview::pro2_layout;
    const wireview::FrameLayout* layout = nullptr;
    wireview::read_with_retry(
        [&] {
            BYTE reply[wireview::max_frame_size + 16]{};
            layout = wireview::wireview2_layout_for(
                measure_reply(port, 0x04, reply, sizeof(reply), cancellation));
            return layout != nullptr;
        },
        [&] { return drain(port); },
        [&] { return cancellation.requested(); });
    return layout;
}

Connection connect(const wireview::Cancellation& cancellation, wireview::ProbeBackoff& backoff) {
    const auto devices = candidates();
    std::vector<std::string> present;
    for (const auto& device : devices) present.push_back(device.id);
    backoff.retain(present);
    for (const auto& device : devices) {
        if (cancellation.requested()) break;
        if (!backoff.ready(device.id, GetTickCount64())) continue;
        // A busy port is not a rejection: keep retrying it at the normal rate.
        Handle port(CreateFileA(device.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr));
        if (port.get() == INVALID_HANDLE_VALUE) continue;
        DCB dcb{};
        dcb.DCBlength = sizeof(dcb);
        COMMTIMEOUTS timeouts{20, 0, 100, 0, 100};
        bool ok = GetCommState(port.get(), &dcb) != FALSE;
        dcb.BaudRate = CBR_115200;
        dcb.ByteSize = 8;
        dcb.Parity = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        dcb.fBinary = TRUE;
        dcb.fParity = dcb.fOutxCtsFlow = dcb.fOutxDsrFlow = FALSE;
        dcb.fOutX = dcb.fInX = dcb.fDsrSensitivity = FALSE;
        dcb.fDtrControl = DTR_CONTROL_ENABLE;
        dcb.fRtsControl = RTS_CONTROL_DISABLE;
        dcb.fErrorChar = dcb.fNull = dcb.fAbortOnError = FALSE;
        auto product = wireview::Product::unknown;
        ok = ok && SetCommState(port.get(), &dcb) && SetCommTimeouts(port.get(), &timeouts)
            && identify_device(port.get(), product, cancellation);
        if (ok) {
            backoff.identified(device.id);
            const auto* layout = select_layout(port.get(), product, cancellation);
            if (!layout) continue;
            return {port.release(), layout, product != wireview::Product::wireview2_phanteks};
        }
        // An interrupted probe says nothing about the device.
        if (!cancellation.requested()) backoff.rejected(device.id, GetTickCount64());
    }
    return {};
}

class SerialTransport : public wireview::Transport {
public:
    bool sample(wireview::Values& values, const wireview::Cancellation& cancellation) override {
        if (cancellation.requested()) return false;
        if (port_.get() == INVALID_HANDLE_VALUE) {
            const auto connection = connect(cancellation, backoff_);
            port_.reset(connection.port);
            layout_ = connection.layout;
            has_fan_ = connection.has_fan;
        }
        if (port_.get() == INVALID_HANDLE_VALUE) return false;
        const bool ok = wireview::read_with_retry(
            [&] {
                BYTE frame[wireview::max_frame_size]{};
                const auto size = layout_->size;
                return request(port_.get(), 0x04, frame, DWORD(size), cancellation)
                    && wireview::decode(frame, size, values, *layout_, has_fan_);
            },
            [&] { return drain(port_.get()); },
            [&] { return cancellation.requested(); });
        if (ok) {
            auto& faults = values[wireview::fault_status_source];
            faults = faults_.confirm(static_cast<std::uint16_t>(faults));
        }
        return ok;
    }
    void close() noexcept override {
        port_.reset();
        faults_.reset();
    }
    void on_pause() noexcept override { backoff_.clear(); }
private:
    Handle port_;
    const wireview::FrameLayout* layout_ = nullptr;
    bool has_fan_ = true;
    wireview::ProbeBackoff backoff_;
    wireview::FaultFilter faults_;
};
SerialTransport transport;
wireview::Monitor monitor(transport);
}

extern "C" DWORD GetSourcesNum() { return DWORD(wireview::source_count); }

extern "C" BOOL SetupSource(DWORD index, HWND parent) {
    if (index != MAXDWORD && index >= wireview::source_count) return FALSE;
    if (!parent) return TRUE; // SDK capability query; never start USB I/O here.
    try { return wireview::show_settings(monitor, parent) ? TRUE : FALSE; }
    catch (...) { return FALSE; }
}

extern "C" BOOL GetSourceDesc(DWORD index, LPMONITORING_SOURCE_DESC desc) {
    if (!desc || index >= wireview::source_count || desc->dwVersion < 0x10000) return FALSE;
    const auto version = desc->dwVersion;
    // Newer SDKs append szEnum and szAlarm without changing the descriptor version.
    // Older hosts allocate a shorter structure, so never write past the original
    // fields: sizeof(*desc) would corrupt the host's memory.
    std::memset(desc, 0, offsetof(MONITORING_SOURCE_DESC, szGroupTemplate)
                             + sizeof(desc->szGroupTemplate));
    desc->dwVersion = version;
    const char* units = "";
    const char* format = "%.1f";
    const char* fixed[] = {"Total power", "Total current", "Average voltage"};
    const char* temp[] = {"Temperature in", "Temperature out", "External temperature 1", "External temperature 2"};
    char label[100]{};
    desc->fltMaxLimit = 100;
    if (index < 3) {
        std::snprintf(label, sizeof(label), "%s", fixed[index]);
        units = index == 0 ? "W" : index == 1 ? "A" : "V";
        desc->fltMaxLimit = index == 0 ? 600.0f : index == 1 ? 60.0f : 15.0f;
    } else if (index < 21) {
        const auto kind = (index - 3) % 3;
        std::snprintf(label, sizeof(label), "Pin %lu %s", (index - 3) / 3 + 1,
                      kind == 0 ? "voltage" : kind == 1 ? "current" : "power");
        units = kind == 0 ? "V" : kind == 1 ? "A" : "W";
        desc->fltMaxLimit = kind == 0 ? 15.0f : kind == 1 ? 15.0f : 150.0f;
    } else if (index < 25) {
        std::snprintf(label, sizeof(label), "%s", temp[index - 21]);
        units = "\xB0" "C";
        desc->fltMinLimit = -40;
        desc->fltMaxLimit = 150;
    } else if (index == wireview::cable_rating_source) {
        std::snprintf(label, sizeof(label), "Cable rating");
        units = "W";
        format = "%.0f";
        desc->fltMaxLimit = 600;
    } else if (index == wireview::max_pin_current_source) {
        std::snprintf(label, sizeof(label), "Max pin current");
        units = "A";
        desc->fltMaxLimit = 15;
    } else if (index == wireview::fault_status_source) {
        std::snprintf(label, sizeof(label), "Fault status");
        format = "%.0f";
        desc->fltMaxLimit = 63; // Six documented fault bits; 0 = no fault.
    } else {
        std::snprintf(label, sizeof(label), "%s", index == 25 ? "Fan duty" : "Connected");
        units = index == 25 ? "%" : "";
        format = "%.0f";
        if (index == 26) desc->fltMaxLimit = 1;
    }
    std::snprintf(desc->szName, sizeof(desc->szName), "WireView %s", label);
    std::snprintf(desc->szGroup, sizeof(desc->szGroup), "WireView");
    std::snprintf(desc->szUnits, sizeof(desc->szUnits), "%s", units);
    std::snprintf(desc->szFormat, sizeof(desc->szFormat), "%s", format);
    desc->dwID = 0xFF; // MONITORING_SOURCE_ID_PLUGIN_MISC
    desc->dwInstance = index;
    return TRUE;
}

extern "C" FLOAT GetSourceData(DWORD index) {
    try { return monitor.read(index); }
    catch (...) { return FLT_MAX; }
}

extern "C" void Uninit() {
    monitor.stop(); // SDK calls Uninit before unloading, outside DllMain.
}
