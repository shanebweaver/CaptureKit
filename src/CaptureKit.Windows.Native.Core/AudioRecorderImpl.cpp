#include "pch.h"
#include "AudioRecorderImpl.h"
#include "SimpleMediaClockFactory.h"
#include "WindowsLocalAudioCaptureSourceFactory.h"
#include "WindowsAudioSinkWriterFactory.h"
#include "NativeExceptionBoundary.h"

namespace
{
    void CancelAudioSessionBestEffort(
        WindowsAudioCaptureSession* session,
        const wchar_t* boundary) noexcept
    {
        if (!session)
        {
            return;
        }

        try
        {
            session->Cancel();
        }
        catch (...)
        {
            const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
            CaptureKit::Native::ReportBoundaryException(boundary, hr);
        }
    }
}

AudioRecorderImpl::AudioRecorderImpl(std::unique_ptr<WindowsAudioCaptureSessionFactory> factory)
    : m_factory(std::move(factory))
{
}

AudioRecorderImpl::AudioRecorderImpl()
    : AudioRecorderImpl(std::make_unique<WindowsAudioCaptureSessionFactory>(
        std::make_unique<SimpleMediaClockFactory>(),
        std::make_unique<WindowsLocalAudioCaptureSourceFactory>(),
        std::make_unique<WindowsAudioSinkWriterFactory>()))
{
}

AudioRecorderImpl::~AudioRecorderImpl()
{
    CancelAudioSessionBestEffort(m_captureSession.get(), L"AudioRecorderImpl::~AudioRecorderImpl");
}

bool AudioRecorderImpl::StartRecording(const AudioRecordingConfig& config, HRESULT* outHr)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_captureSession)
    {
        if (outHr) *outHr = E_NOT_VALID_STATE;
        return false;
    }

    HRESULT createHr = S_OK;
    auto session = m_factory->CreateSession(config, &createHr);
    if (!session)
    {
        if (outHr) *outHr = FAILED(createHr) ? createHr : E_FAIL;
        return false;
    }

    if (m_audioSampleCallback)
    {
        const HRESULT callbackHr = session->SetAudioSampleCallback(m_audioSampleCallback);
        if (FAILED(callbackHr))
        {
            CancelAudioSessionBestEffort(
                session.get(),
                L"AudioRecorderImpl::StartRecording callback rollback");
            if (outHr) *outHr = callbackHr;
            return false;
        }
    }

    if (m_recordedAudioSampleCallback)
    {
        const HRESULT callbackHr = session->SetRecordedAudioSampleCallback(m_recordedAudioSampleCallback);
        if (FAILED(callbackHr))
        {
            CancelAudioSessionBestEffort(session.get(), L"AudioRecorderImpl::StartRecording recorded callback rollback");
            if (outHr) *outHr = callbackHr;
            return false;
        }
    }

    HRESULT hr = S_OK;
    if (!session->Start(&hr))
    {
        if (outHr) *outHr = hr;
        return false;
    }

    m_captureSession = std::move(session);
    if (outHr) *outHr = S_OK;
    return true;
}

bool AudioRecorderImpl::PauseRecording()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_captureSession)
    {
        return false;
    }

    m_captureSession->Pause();
    return true;
}

bool AudioRecorderImpl::ResumeRecording()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_captureSession)
    {
        return false;
    }

    m_captureSession->Resume();
    return true;
}

std::unique_ptr<WindowsAudioCaptureSession> AudioRecorderImpl::TakeSession()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::move(m_captureSession);
}

bool AudioRecorderImpl::StopRecording(HRESULT* outHr)
{
    auto session = TakeSession();
    if (!session)
    {
        if (outHr) *outHr = E_ILLEGAL_METHOD_CALL;
        return false;
    }
    return session->Stop(outHr);
}

bool AudioRecorderImpl::CancelRecording()
{
    auto session = TakeSession();
    if (!session) return false;
    session->Cancel();
    return true;
}

bool AudioRecorderImpl::SetAudioCaptureEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_captureSession)
    {
        return false;
    }

    m_captureSession->ToggleAudioCapture(enabled);
    return true;
}

bool AudioRecorderImpl::SetAudioInputSource(const wchar_t* sourceId)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_captureSession)
    {
        return false;
    }

    return m_captureSession->SetAudioInputSource(sourceId);
}

bool AudioRecorderImpl::SetAudioInputVolume(uint32_t volumePercentage)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_captureSession)
    {
        return false;
    }

    m_captureSession->SetAudioInputVolume(volumePercentage);
    return true;
}

HRESULT AudioRecorderImpl::SetAudioSampleCallback(AudioSampleCallback callback) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_captureSession)
        {
            const HRESULT hr = m_captureSession->SetAudioSampleCallback(callback);
            if (FAILED(hr))
            {
                return hr;
            }
        }

        m_audioSampleCallback = callback;
        return S_OK;
    }
    catch (...)
    {
        const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
        CaptureKit::Native::ReportBoundaryException(
            L"AudioRecorderImpl::SetAudioSampleCallback",
            hr);
        return hr;
    }
}

HRESULT AudioRecorderImpl::SetRecordedAudioSampleCallback(RecordedAudioSampleCallback callback) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_captureSession)
        {
            const HRESULT hr = m_captureSession->SetRecordedAudioSampleCallback(callback);
            if (FAILED(hr)) return hr;
        }
        m_recordedAudioSampleCallback = callback;
        return S_OK;
    }
    catch (...)
    {
        const HRESULT hr = CaptureKit::Native::HResultFromCurrentException();
        CaptureKit::Native::ReportBoundaryException(L"AudioRecorderImpl::SetRecordedAudioSampleCallback", hr);
        return hr;
    }
}
