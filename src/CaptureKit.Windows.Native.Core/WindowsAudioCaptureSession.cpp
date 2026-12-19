#include "pch.h"
#include "WindowsAudioCaptureSession.h"
#include "MediaTimeConstants.h"
#include "NativeExceptionBoundary.h"
#include "RecorderCallbackContext.h"
#include <strsafe.h>
#include <cassert>
#include <ks.h>
#include <ksmedia.h>
#include <limits>

namespace
{
    // The capture callback and Stop must observe failures through the same HRESULT boundary.
    template<typename Operation>
    HRESULT RunWriterOperation(const wchar_t* name, Operation operation) noexcept
    {
        try
        {
            const HRESULT hr = operation();
            return hr == S_OK || FAILED(hr) ? hr : E_FAIL;
        }
        catch (...)
        {
            const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
            CaptureKit::Native::ReportBoundaryException(name, hr);
            return hr;
        }
    }

    size_t FormatByteCount(const WAVEFORMATEX& format)
    {
        return sizeof(WAVEFORMATEX) + (format.wFormatTag == WAVE_FORMAT_PCM ? 0 : format.cbSize);
    }

    RecordedAudioSampleData DescribeFormat(const WAVEFORMATEX& format)
    {
        RecordedAudioSampleData data{};
        data.sampleRate = format.nSamplesPerSec;
        data.channels = format.nChannels;
        data.bitsPerSample = format.wBitsPerSample;
        data.blockAlign = format.nBlockAlign;
        data.validBitsPerSample = format.wBitsPerSample;
        if (format.wFormatTag == WAVE_FORMAT_PCM)
        {
            data.encoding = AudioSampleEncoding::PcmInteger;
        }
        else if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        {
            data.encoding = AudioSampleEncoding::IeeeFloat;
        }
        else if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
            format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
        {
            const auto& extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format);
            data.validBitsPerSample = extended.Samples.wValidBitsPerSample;
            if (IsEqualGUID(extended.SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
            {
                data.encoding = AudioSampleEncoding::PcmInteger;
            }
            else if (IsEqualGUID(extended.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            {
                data.encoding = AudioSampleEncoding::IeeeFloat;
            }
        }

        // Do not present malformed or unfamiliar layouts as decodable PCM/float.
        if (data.bitsPerSample == 0 || data.bitsPerSample % 8 != 0 ||
            static_cast<UINT32>(data.channels) * (data.bitsPerSample / 8) != data.blockAlign ||
            data.validBitsPerSample == 0 || data.validBitsPerSample > data.bitsPerSample ||
            (data.encoding == AudioSampleEncoding::IeeeFloat &&
                ((data.bitsPerSample != 32 && data.bitsPerSample != 64) ||
                 data.validBitsPerSample != data.bitsPerSample)))
        {
            data.encoding = AudioSampleEncoding::Unknown;
        }
        return data;
    }
}

WindowsAudioCaptureSession::WindowsAudioCaptureSession(
    const AudioRecordingConfig& config,
    std::unique_ptr<IMediaClock> mediaClock,
    std::unique_ptr<IAudioCaptureSource> audioCaptureSource,
    std::unique_ptr<IAudioSinkWriter> sinkWriter)
    : m_config(config)
    , m_mediaClock(std::move(mediaClock))
    , m_audioCaptureSource(std::move(audioCaptureSource))
    , m_sinkWriter(std::move(sinkWriter))
{
}

WindowsAudioCaptureSession::~WindowsAudioCaptureSession()
{
    try
    {
        Cancel();
    }
    catch (...)
    {
        const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
        CaptureKit::Native::ReportBoundaryException(
            L"WindowsAudioCaptureSession::~WindowsAudioCaptureSession",
            hr);
    }
}

bool WindowsAudioCaptureSession::Initialize(HRESULT* outHr)
{
    HRESULT hr = S_OK;

    if (m_stateMachine.GetState() != CaptureSessionState::Created)
    {
        if (m_stateMachine.GetState() == CaptureSessionState::Initialized)
        {
            if (outHr) *outHr = S_OK;
            return true;
        }

        if (outHr) *outHr = E_ILLEGAL_STATE_CHANGE;
        return false;
    }

    if (!m_config.IsValid() || !m_mediaClock || !m_audioCaptureSource || !m_sinkWriter)
    {
        m_stateMachine.TryTransitionTo(CaptureSessionState::Failed);
        if (outHr) *outHr = E_INVALIDARG;
        return false;
    }

    m_mediaClock->SetClockAdvancer(m_audioCaptureSource.get());

    if (!m_audioCaptureSource->Initialize(&hr))
    {
        m_stateMachine.TryTransitionTo(CaptureSessionState::Failed);
        if (outHr) *outHr = hr;
        return false;
    }

    WAVEFORMATEX* audioFormat = m_audioCaptureSource->GetFormat();
    m_audioAvailable = audioFormat != nullptr && audioFormat->nBlockAlign != 0 &&
        audioFormat->nSamplesPerSec != 0 && audioFormat->nChannels != 0;
    if (!m_audioAvailable)
    {
        m_stateMachine.TryTransitionTo(CaptureSessionState::Failed);
        if (outHr) *outHr = E_FAIL;
        return false;
    }

    const auto* formatBytes = reinterpret_cast<const uint8_t*>(audioFormat);
    m_outputFormat.assign(formatBytes, formatBytes + FormatByteCount(*audioFormat));
    m_recordedFormat = DescribeFormat(*audioFormat);

    if (!m_sinkWriter->Initialize(m_config.outputPath.c_str(), audioFormat, &hr))
    {
        m_stateMachine.TryTransitionTo(CaptureSessionState::Failed);
        if (outHr) *outHr = hr;
        return false;
    }

    SetupAudioCallback();
    m_stateMachine.TryTransitionTo(CaptureSessionState::Initialized);
    if (outHr) *outHr = S_OK;
    return true;
}

bool WindowsAudioCaptureSession::Start(HRESULT* outHr)
{
    HRESULT hr = S_OK;

    if (!m_stateMachine.CanTransitionTo(CaptureSessionState::Active))
    {
        if (m_stateMachine.GetState() == CaptureSessionState::Active)
        {
            if (outHr) *outHr = S_OK;
            return true;
        }

        if (outHr) *outHr = E_ILLEGAL_STATE_CHANGE;
        return false;
    }

    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    m_mediaClock->Start(qpc.QuadPart);

    m_audioCaptureSource->SetEnabled(m_config.audioEnabled);
    m_audioCaptureSource->SetVolume(m_config.audioInputVolumePercentage);

    if (!m_audioCaptureSource->Start(&hr))
    {
        m_stateMachine.TryTransitionTo(CaptureSessionState::Failed);
        if (outHr) *outHr = hr;
        return false;
    }

    m_stateMachine.TryTransitionTo(CaptureSessionState::Active);
    if (outHr) *outHr = S_OK;
    return true;
}

bool WindowsAudioCaptureSession::Stop(HRESULT* outHr)
{
    return Complete(false, outHr);
}

void WindowsAudioCaptureSession::Cancel()
{
    Complete(true, nullptr);
}

bool WindowsAudioCaptureSession::Complete(bool discard, HRESULT* outHr)
{
    CaptureSessionState state = m_stateMachine.GetState();
    if (m_cleanupCompleted || state == CaptureSessionState::Created || state == CaptureSessionState::Stopped)
    {
        if (outHr) *outHr = m_audioWriteError;
        return SUCCEEDED(m_audioWriteError);
    }

    m_isShuttingDown.store(true, std::memory_order_release);
    {
        // Drain any in-flight write/callback before releasing its registration.
        std::lock_guard<std::mutex> lock(m_audioWriteMutex);
        m_audioCallbackHandle.Unregister();
        m_recordedCallbackHandle.Unregister();
    }

    if (m_audioCaptureSource)
    {
        m_audioCaptureSource->Stop();
        m_audioCaptureSource->SetAudioSampleReadyCallback(nullptr);
    }

    m_audioCallbackRegistry.Clear();
    m_recordedCallbackRegistry.Clear();

    if (m_mediaClock)
    {
        m_mediaClock->Pause();
    }

    if (m_sinkWriter)
    {
        // A failure upstream of the writer (e.g. format drift) must not publish
        // an otherwise valid prefix. Always release resources and keep the first error.
        const bool publish = !discard && SUCCEEDED(m_audioWriteError) &&
            (state == CaptureSessionState::Active || state == CaptureSessionState::Paused);
        const HRESULT hr = publish
            ? RunWriterOperation(L"IAudioSinkWriter::Finalize", [this] { return m_sinkWriter->Finalize(); })
            : RunWriterOperation(L"IAudioSinkWriter::Discard", [this] { return m_sinkWriter->Discard(); });
        if (SUCCEEDED(m_audioWriteError))
        {
            m_audioWriteError = hr;
        }
    }

    if (m_mediaClock)
    {
        m_mediaClock->Reset();
    }

    m_stateMachine.TryTransitionTo(CaptureSessionState::Stopped);
    m_isShuttingDown.store(false, std::memory_order_release);
    m_cleanupCompleted = true;
    if (outHr) *outHr = m_audioWriteError;
    return SUCCEEDED(m_audioWriteError);
}

void WindowsAudioCaptureSession::Pause()
{
    std::lock_guard<std::mutex> lock(m_audioWriteMutex);
    if (m_stateMachine.GetState() == CaptureSessionState::Active && m_mediaClock)
    {
        m_mediaClock->Pause();
        m_stateMachine.TryTransitionTo(CaptureSessionState::Paused);
    }
}

void WindowsAudioCaptureSession::Resume()
{
    std::lock_guard<std::mutex> lock(m_audioWriteMutex);
    if (m_stateMachine.GetState() == CaptureSessionState::Paused && m_mediaClock)
    {
        m_mediaClock->Resume();
        m_stateMachine.TryTransitionTo(CaptureSessionState::Active);
    }
}

void WindowsAudioCaptureSession::ToggleAudioCapture(bool enabled)
{
    if (m_audioCaptureSource && m_audioCaptureSource->IsRunning())
    {
        m_audioCaptureSource->SetEnabled(enabled);
    }
}

bool WindowsAudioCaptureSession::SetAudioInputSource(const wchar_t* sourceId)
{
    if (!m_audioCaptureSource)
    {
        return false;
    }

    HRESULT hr = S_OK;
    bool wasEnabled = m_audioCaptureSource->IsEnabled();
    if (!m_audioCaptureSource->SetInputDeviceId(sourceId, &hr))
    {
        wchar_t message[256]{};
        StringCchPrintfW(
            message,
            ARRAYSIZE(message),
            L"[CaptureInterop Audio] Audio input source switch failed. HRESULT=0x%08X\r\n",
            static_cast<unsigned int>(hr));
        OutputDebugStringW(message);
        return false;
    }

    m_audioAvailable = m_audioCaptureSource->GetFormat() != nullptr;
    m_audioCaptureSource->SetEnabled(wasEnabled);
    return true;
}

void WindowsAudioCaptureSession::SetAudioInputVolume(uint32_t volumePercentage)
{
    if (m_audioCaptureSource)
    {
        m_audioCaptureSource->SetVolume(volumePercentage);
    }
}

HRESULT WindowsAudioCaptureSession::SetAudioSampleCallback(AudioSampleCallback callback) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_audioWriteMutex);
        if (m_audioCallbackHandle.IsValid())
        {
            m_audioCallbackHandle.Unregister();
        }

        if (callback)
        {
            m_audioCallbackHandle = m_audioCallbackRegistry.Register([callback](const AudioSampleData& data) {
                CaptureKit::Native::RecorderCallbackScope callbackScope;
                callback(const_cast<AudioSampleData*>(&data));
            });
        }

        return S_OK;
    }
    catch (...)
    {
        const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
        CaptureKit::Native::ReportBoundaryException(
            L"WindowsAudioCaptureSession::SetAudioSampleCallback",
            hr);
        return hr;
    }
}

HRESULT WindowsAudioCaptureSession::SetRecordedAudioSampleCallback(RecordedAudioSampleCallback callback) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_audioWriteMutex);
        m_recordedCallbackHandle.Unregister();
        if (callback)
        {
            m_recordedCallbackHandle = m_recordedCallbackRegistry.Register([callback](const RecordedAudioSampleData& data) {
                CaptureKit::Native::RecorderCallbackScope callbackScope;
                callback(&data);
            });
        }
        return S_OK;
    }
    catch (...)
    {
        const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
        CaptureKit::Native::ReportBoundaryException(
            L"WindowsAudioCaptureSession::SetRecordedAudioSampleCallback", hr);
        return hr;
    }
}

void WindowsAudioCaptureSession::SetupAudioCallback()
{
    if (!m_audioAvailable)
    {
        return;
    }

    m_audioCaptureSource->SetAudioSampleReadyCallback(
        [this](const AudioSampleReadyEventArgs& args) {
            std::lock_guard<std::mutex> lock(m_audioWriteMutex);
            if (m_isShuttingDown.load(std::memory_order_acquire) ||
                FAILED(m_audioWriteError) ||
                m_stateMachine.GetState() != CaptureSessionState::Active)
            {
                return;
            }

            if (!args.pFormat || args.data.empty() || args.data.size() > UINT32_MAX ||
                args.pFormat->nBlockAlign == 0 || args.data.size() % args.pFormat->nBlockAlign != 0)
            {
                return;
            }

            // The writer and the PCM callback timeline share a fixed input format.
            if (FormatByteCount(*args.pFormat) != m_outputFormat.size() ||
                memcmp(args.pFormat, m_outputFormat.data(), m_outputFormat.size()) != 0)
            {
                m_audioWriteError = E_INVALIDARG;
                m_audioCaptureSource->SetEnabled(false);
                return;
            }

            const auto numFrames = static_cast<UINT32>(args.data.size() / m_recordedFormat.blockAlign);
            if (m_recordedFrames > (std::numeric_limits<LONGLONG>::max)() - numFrames)
            {
                m_audioWriteError = HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
                return;
            }

            const HRESULT hr = RunWriterOperation(L"IAudioSinkWriter::WriteAudioSample",
                [this, &args] { return m_sinkWriter->WriteAudioSample(args.data, args.timestamp); });
            if (FAILED(hr))
            {
                // A failed writer can have partially written a buffer. Do not resume
                // counting or publish a timeline that claims those bytes succeeded.
                m_audioWriteError = hr;
                m_audioCaptureSource->SetEnabled(false);
                return;
            }

            RecordedAudioSampleData recordedData = m_recordedFormat;
            recordedData.pData = args.data.data();
            recordedData.firstFrame = m_recordedFrames;
            recordedData.numFrames = numFrames;
            m_recordedFrames += numFrames;
            if (m_recordedCallbackRegistry.HasCallbacks())
            {
                m_recordedCallbackRegistry.Invoke(recordedData);
            }

            if (m_audioCallbackRegistry.HasCallbacks())
            {
                AudioSampleData sampleData{};
                sampleData.pData = args.data.data();
                sampleData.numFrames = numFrames;
                sampleData.timestamp = args.timestamp;
                sampleData.sampleRate = args.pFormat->nSamplesPerSec;
                sampleData.channels = args.pFormat->nChannels;
                sampleData.bitsPerSample = args.pFormat->wBitsPerSample;

                m_audioCallbackRegistry.Invoke(sampleData);
            }
        });
}
