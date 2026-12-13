#pragma once

#include "IntegerPcmSource.h"
#include "PcmTypes.h"

#include <windows.h>

#include <array>
#include <cstdint>
#include <string>

namespace ammod::audio_v2 {

// Lifecycle notifications are optional and diagnostic-only. They are invoked
// on the thread that performs the corresponding sink operation and carry the
// HRESULT observed at the operation boundary.
enum class WasapiSinkLifecycleEvent : std::uint8_t {
    OpenEnter,
    OpenExit,
    InitializeEnter,
    InitializeExit,
    StartEnter,
    StartExit,
    StopEnter,
    StopExit,
    CloseEnter,
    CloseExit,
    // ASIO output sink phases.
    AsioDriverLoad,
    AsioBufferSize,
    AsioSampleRate,
    AsioBuffersCreated,
    AsioStarted,
    AsioStopped,
    AsioBuffersDisposed,
};

using WasapiSinkLifecycleCallback = void (*)(
    void* context, WasapiSinkLifecycleEvent event, HRESULT result) noexcept;

// Optional free-form diagnostics for non-real-time paths (Open/Start/Stop/Close).
// Never invoked from the ASIO bufferSwitch callback.
using SinkDetailCallback = void (*)(void* context, const wchar_t* text) noexcept;

struct WasapiSinkConfig final {
    PcmFormat format{};
    std::array<PcmFormat, kMaxFormatCandidates> formatCandidates{};
    std::uint32_t formatCandidateCount{};
    std::wstring endpointId;
    std::uint32_t periodFrames{};
    std::uint32_t alignmentRetries{2};
    bool allowResampling{};
    // One zero-filled device period before the first media packet. Opt-in
    // for an endpoint rebuilt after pause; never consume/drop source frames.
    bool primeWithSilence{};
    // Non-owning producer notification. The coordinator owns this handle and
    // keeps it valid until the sink has stopped and closed.
    HANDLE sourceReadyEvent{};
    void* lifecycleContext{};
    WasapiSinkLifecycleCallback onLifecycle{};
    void* detailContext{};
    SinkDetailCallback onDetail{};
};

struct WasapiSinkStats final {
    std::uint64_t submittedFrames{};
    std::uint64_t submittedBuffers{};
    std::uint64_t controlledSilenceFrames{};
    std::uint64_t sourceWaits{};
    std::uint64_t underruns{};
    std::uint64_t getBufferFailures{};
    std::uint64_t releaseBufferFailures{};
    HRESULT lastError{S_OK};
    std::uint64_t clockPosition{};
    std::uint64_t clockTarget{};
    std::uint64_t clockFrequency{};
    std::uint64_t drainElapsedMs{};
    HRESULT clockReadResult{S_OK};
    std::uint64_t clientStarts{};
    std::uint64_t startsBeforeFirstBuffer{};
    bool endOfStreamSubmitted{};
    bool endOfStreamComplete{};
};

enum class WasapiSinkState : std::uint8_t {
    Closed,
    Open,
    Running,
    Faulted,
};

} // namespace ammod::audio_v2
