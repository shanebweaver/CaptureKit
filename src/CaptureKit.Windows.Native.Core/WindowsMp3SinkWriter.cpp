#include "pch.h"
#include "WindowsMp3SinkWriter.h"
#include "MediaFoundationLifecycleManager.h"
#include "Mp3Encoder.h"
#include "NativeExceptionBoundary.h"
#include <filesystem>
#include <wil/resource.h>

namespace
{
    // Only publish a new path after all writes, drain, flush and close succeed.
    // A competing file, including one created during capture, always wins.
    class PendingMp3 final
    {
    public:
        explicit PendingMp3(const wchar_t* path)
            : m_target(std::filesystem::absolute(path))
        {
            THROW_HR_IF(E_INVALIDARG, _wcsicmp(m_target.extension().c_str(), L".mp3") != 0);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_FILE_EXISTS),
                GetFileAttributesW(m_target.c_str()) != INVALID_FILE_ATTRIBUTES);
            const auto error = GetLastError();
            THROW_HR_IF(HRESULT_FROM_WIN32(error), error != ERROR_FILE_NOT_FOUND);
            GUID id{};
            THROW_IF_FAILED(CoCreateGuid(&id));
            wchar_t name[40]{};
            THROW_HR_IF(E_FAIL, !StringFromGUID2(id, name, ARRAYSIZE(name)));
            m_staging = m_target.parent_path() / name;
            m_staging += L".mp3.partial";
            m_file.reset(CreateFileW(m_staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, nullptr));
            THROW_LAST_ERROR_IF(!m_file);
        }

        ~PendingMp3()
        {
            m_file.reset();
            if (!m_staging.empty()) DeleteFileW(m_staging.c_str());
        }

        void Write(std::span<const uint8_t> data)
        {
            DWORD written = 0;
            THROW_IF_WIN32_BOOL_FALSE(WriteFile(m_file.get(), data.data(),
                static_cast<DWORD>(data.size()), &written, nullptr));
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_WRITE_FAULT), written != data.size());
        }

        void Commit()
        {
            THROW_IF_WIN32_BOOL_FALSE(FlushFileBuffers(m_file.get()));
            THROW_IF_WIN32_BOOL_FALSE(CloseHandle(m_file.release()));
            THROW_IF_WIN32_BOOL_FALSE(MoveFileExW(m_staging.c_str(), m_target.c_str(), 0));
            m_staging.clear();
        }

    private:
        std::filesystem::path m_target;
        std::filesystem::path m_staging;
        wil::unique_hfile m_file;
    };
}

WindowsMp3SinkWriter::~WindowsMp3SinkWriter()
{
    Discard();
}

bool WindowsMp3SinkWriter::Initialize(const wchar_t* outputPath, WAVEFORMATEX* format, long* outHr)
{
    std::lock_guard lock(m_mutex);
    if (m_started || !outputPath || !*outputPath || !format)
    {
        if (outHr) *outHr = m_started ? E_ILLEGAL_STATE_CHANGE : E_INVALIDARG;
        return false;
    }

    m_started = true;
    try
    {
        m_worker = std::thread(&WindowsMp3SinkWriter::Run, this, outputPath, format);
        m_reply.acquire(); // The worker no longer borrows the path or format.
        if (FAILED(m_result)) m_worker.join();
    }
    catch (...)
    {
        m_result = CaptureKit::Native::HResultFromCurrentException();
    }
    if (outHr) *outHr = m_result;
    return SUCCEEDED(m_result);
}

long WindowsMp3SinkWriter::WriteAudioSample(std::span<const uint8_t> data, int64_t)
{
    return Send(Command::Write, data);
}

long WindowsMp3SinkWriter::Finalize()
{
    return Send(Command::Finish);
}

long WindowsMp3SinkWriter::Discard()
{
    return Send(Command::Discard);
}

long WindowsMp3SinkWriter::Send(Command command, std::span<const uint8_t> data)
{
    std::lock_guard lock(m_mutex);
    if (!m_worker.joinable())
    {
        if (!m_started) return MF_E_NOT_INITIALIZED;
        return command == Command::Write && SUCCEEDED(m_result) ? MF_E_SHUTDOWN : m_result;
    }

    // One borrowed packet at a time. Never queue unbounded audio or acknowledge
    // a write before the worker has consumed the caller's buffer.
    m_command = command;
    m_packet = data;
    m_request.release();
    m_reply.acquire();
    m_packet = {};
    if (command != Command::Write || FAILED(m_result)) m_worker.join();
    return m_result;
}

void WindowsMp3SinkWriter::Run(const wchar_t* path, const WAVEFORMATEX* format) noexcept
{
    try
    {
        THROW_IF_FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        auto com = wil::scope_exit([] { CoUninitialize(); });
        MediaFoundationLifecycleManager mf;
        THROW_IF_FAILED(mf.GetInitializationResult());

        PendingMp3 output(path);
        Mp3Encoder encoder(*format, [&](auto bytes) { output.Write(bytes); });
        for (;;)
        {
            m_reply.release();
            m_request.acquire();
            if (m_command != Command::Write) break;
            encoder.Write(m_packet);
        }
        if (m_command == Command::Finish)
        {
            encoder.Drain();
            output.Commit();
        }
        else
        {
            m_result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }
    }
    catch (...)
    {
        m_result = CaptureKit::Native::HResultFromCurrentException();
    }
    m_reply.release();
}
