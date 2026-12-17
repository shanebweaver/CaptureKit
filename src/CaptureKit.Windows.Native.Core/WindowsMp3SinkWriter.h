#pragma once
#include "IAudioSinkWriter.h"
#include <mutex>
#include <semaphore>
#include <thread>

// One instance per recording. The worker owns the COM apartment and all MF
// objects, even if Initialize, WriteAudioSample and Finalize use different threads.
class WindowsMp3SinkWriter final : public IAudioSinkWriter
{
public:
    ~WindowsMp3SinkWriter() override;

    bool Initialize(const wchar_t* outputPath, WAVEFORMATEX* audioFormat, long* outHr) override;
    long WriteAudioSample(std::span<const uint8_t> data, int64_t timestamp) override;
    long Finalize() override;
    long Discard() override;

private:
    enum class Command { Write, Finish, Discard };
    void Run(const wchar_t* path, const WAVEFORMATEX* format) noexcept;
    long Send(Command command, std::span<const uint8_t> data = {});

    std::mutex m_mutex;
    std::thread m_worker;
    std::binary_semaphore m_request{ 0 };
    std::binary_semaphore m_reply{ 0 };
    Command m_command = Command::Write;
    std::span<const uint8_t> m_packet;
    long m_result = S_OK;
    bool m_started = false;
};
