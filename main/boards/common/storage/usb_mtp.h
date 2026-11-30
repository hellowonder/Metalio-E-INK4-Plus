#pragma once

#include <functional>

class UsbMtp {
public:
    enum class State { Disabled, Enabling, Enabled, Disabling, Failed, Unsupported, Busy };
    enum class Progress { None, Prepare, Register, StartUsb, Reconnect, StopUsb, StopClass, Restore };
    Progress GetProgress() const;
    enum class Error {
        None,
        UsbRoleBusy,
        SdNotMounted,
        SdBusy,
        MtpDriverInstall,
        StorageRegister,
        UsbDriverInstall,
        UsbDriverStop,
        MtpDriverStop,
        WorkerTaskCreate,
        SdTransition,
    };
    using UiNotifyFn = std::function<void()>;
    static UsbMtp& GetInstance();
    void Toggle();
    void DisableIfActive();
    unsigned ProtocolStatus() const;
    bool IsSupported() const;
    bool IsActive() const;
    bool IsHostConnected() const;
    bool IsBusy() const;
    State GetState() const;
    Error GetLastError() const;
    int GetLastErrorCode() const;
    void SetUiNotify(UiNotifyFn fn);
private:
    UsbMtp() = default;
};
