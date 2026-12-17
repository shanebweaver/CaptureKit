#include "pch.h"
#include "Mp3Encoder.h"
#include "MediaTimeConstants.h"
#include <algorithm>
#include <bit>
#include <wmcodecdsp.h>
#include <wil/resource.h>

namespace
{
    constexpr DWORD BytesPerSecond = 192000 / 8;
    constexpr DWORD FramesPerPacket = 4096;

    DWORD TargetRate(DWORD rate)
    {
        return rate == 32000 || rate == 48000 ? rate : 44100;
    }

    // Return the validated size of the format supplied by WASAPI. Larger layouts
    // need an explicit speaker mask so Windows knows how to downmix them.
    UINT32 Validate(const WAVEFORMATEX& format)
    {
        bool pcm = format.wFormatTag == WAVE_FORMAT_PCM;
        bool floating = format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        const auto bits = format.wBitsPerSample;
        WORD valid = bits;
        DWORD mask = 0;
        UINT32 size = sizeof(WAVEFORMATEX);
        if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        {
            size = sizeof(WAVEFORMATEXTENSIBLE);
            THROW_HR_IF(MF_E_INVALIDMEDIATYPE, format.cbSize != size - sizeof(WAVEFORMATEX));
            const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format);
            pcm = ext.SubFormat == KSDATAFORMAT_SUBTYPE_PCM;
            floating = ext.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            mask = ext.dwChannelMask;
            valid = ext.Samples.wValidBitsPerSample;
        }
        else
        {
            THROW_HR_IF(MF_E_INVALIDMEDIATYPE, format.cbSize != 0);
        }

        THROW_HR_IF(MF_E_INVALIDMEDIATYPE,
            !format.nChannels || !format.nSamplesPerSec || !valid || valid > bits ||
            (mask && std::popcount(mask) != format.nChannels) || (!mask && format.nChannels > 2) ||
            (!pcm && !floating) || (floating && (bits != 32 || valid != 32)) ||
            (bits != 8 && bits != 16 && bits != 24 && bits != 32) ||
            format.nBlockAlign != format.nChannels * (bits / 8) ||
            format.nAvgBytesPerSec != uint64_t(format.nSamplesPerSec) * format.nBlockAlign);
        return size;
    }

    wil::com_ptr<IMFMediaType> OutputType(IMFTransform* encoder, DWORD rate, WORD channels)
    {
        wil::com_ptr<IMFMediaType> mono;
        for (DWORD index = 0; ; ++index)
        {
            wil::com_ptr<IMFMediaType> type;
            const HRESULT hr = encoder->GetOutputAvailableType(0, index, type.put());
            if (hr == MF_E_NO_MORE_TYPES) break;
            THROW_IF_FAILED(hr);
            if (MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0) != rate ||
                MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_NUM_CHANNELS, 0) != channels)
            {
                continue;
            }

            const auto bytes = MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 0);
            if (bytes == BytesPerSecond) return type;
            if (channels == 1 && bytes == 128000 / 8) mono = std::move(type);
        }

        // Windows may only advertise up to 128 kbps mono. Preserve codec attributes
        // on a fresh type and verify the negotiated profile in every MPEG header.
        THROW_HR_IF(MF_E_INVALIDMEDIATYPE, !mono);
        wil::com_ptr<IMFMediaType> type;
        THROW_IF_FAILED(MFCreateMediaType(type.put()));
        THROW_IF_FAILED(mono->CopyAllItems(type.get()));
        THROW_IF_FAILED(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, BytesPerSecond));
        return type;
    }

    void Begin(IMFTransform* transform)
    {
        THROW_IF_FAILED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        THROW_IF_FAILED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    }

    // Pull synchronously after each push and again after end of stream. No queue
    // of accepted but unprocessed capture packets accumulates behind the caller.
    template<typename Consume>
    void Process(IMFTransform* transform, IMFSample* input, Consume consume)
    {
        if (!input)
        {
            THROW_IF_FAILED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0));
            THROW_IF_FAILED(transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
        }

        MFT_OUTPUT_STREAM_INFO info{};
        THROW_IF_FAILED(transform->GetOutputStreamInfo(0, &info));
        bool pending = input != nullptr;
        for (;;)
        {
            if (pending)
            {
                const HRESULT hr = transform->ProcessInput(0, input, 0);
                // If the transform is full, consume output and retry this exact sample.
                pending = hr == MF_E_NOTACCEPTING;
                if (!pending) THROW_IF_FAILED(hr);
            }

            MFT_OUTPUT_DATA_BUFFER output{};
            wil::com_ptr<IMFSample> sample;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES))
            {
                wil::com_ptr<IMFMediaBuffer> buffer;
                THROW_IF_FAILED(MFCreateAlignedMemoryBuffer(std::max(info.cbSize, 65536UL),
                    info.cbAlignment ? info.cbAlignment - 1 : 0, buffer.put()));
                THROW_IF_FAILED(MFCreateSample(sample.put()));
                THROW_IF_FAILED(sample->AddBuffer(buffer.get()));
                output.pSample = sample.get();
            }

            DWORD status = 0;
            const HRESULT hr = transform->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) output.pEvents->Release();
            if (!sample) sample.attach(output.pSample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
            {
                THROW_HR_IF(E_UNEXPECTED, pending);
                break;
            }
            THROW_IF_FAILED(hr);
            THROW_HR_IF(E_UNEXPECTED, !sample || !output.pSample);
            consume(sample.get());
        }
        if (!input)
        {
            THROW_IF_FAILED(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0));
        }
    }

    void Stamp(IMFSample* sample, DWORD rate, WORD stride, uint64_t& frames)
    {
        DWORD length = 0;
        THROW_IF_FAILED(sample->GetTotalLength(&length));
        THROW_HR_IF(MF_E_INVALID_STREAM_DATA, !length || length % stride != 0);
        const auto time = [rate](uint64_t position) -> LONGLONG
        {
            constexpr auto ticks = MediaTimeConstants::TicksPerSecond();
            const auto seconds = position / rate;
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW), seconds >= INT64_MAX / ticks);
            return static_cast<LONGLONG>(seconds * ticks + position % rate * ticks / rate);
        };
        const auto start = time(frames);
        frames += length / stride;
        THROW_IF_FAILED(sample->SetSampleTime(start));
        THROW_IF_FAILED(sample->SetSampleDuration(time(frames) - start));
    }
}

Mp3Encoder::Mp3Encoder(const WAVEFORMATEX& source, WriteBytes write)
    : m_write(std::move(write))
    , m_sourceRate(source.nSamplesPerSec)
    , m_rate(TargetRate(m_sourceRate))
    , m_channels(std::min<WORD>(source.nChannels, 2))
    , m_stride(source.nBlockAlign)
{
    const UINT32 sourceSize = Validate(source);
    THROW_IF_FAILED(CoCreateInstance(__uuidof(MP3ACMCodecWrapper), nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m_encoder.put())));
    auto output = OutputType(m_encoder.get(), m_rate, m_channels);
    THROW_IF_FAILED(m_encoder->SetOutputType(0, output.get(), 0));

    wil::com_ptr<IMFMediaType> pcm;
    THROW_IF_FAILED(MFCreateMediaType(pcm.put()));
    const WORD stride = 2 * m_channels;
    const WAVEFORMATEX target{ WAVE_FORMAT_PCM, m_channels, m_rate, m_rate * stride, stride, 16, 0 };
    THROW_IF_FAILED(MFInitMediaTypeFromWaveFormatEx(pcm.get(), &target, sizeof(target)));
    THROW_IF_FAILED(m_encoder->SetInputType(0, pcm.get(), 0));
    if (m_rate != m_sourceRate || m_channels != source.nChannels || source.wBitsPerSample != 16)
    {
        wil::com_ptr<IMFMediaType> input;
        THROW_IF_FAILED(MFCreateMediaType(input.put()));
        THROW_IF_FAILED(MFInitMediaTypeFromWaveFormatEx(input.get(), &source, sourceSize));
        THROW_IF_FAILED(CoCreateInstance(__uuidof(CResamplerMediaObject), nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m_converter.put())));
        THROW_IF_FAILED(m_converter->SetInputType(0, input.get(), 0));
        THROW_IF_FAILED(m_converter->SetOutputType(0, pcm.get(), 0));
        Begin(m_converter.get());
    }
    Begin(m_encoder.get());
}

void Mp3Encoder::Write(std::span<const uint8_t> data)
{
    THROW_HR_IF(E_INVALIDARG, data.empty() || data.size() % m_stride);
    while (!data.empty())
    {
        const auto bytes = static_cast<DWORD>(std::min<size_t>(data.size(), FramesPerPacket * m_stride));
        wil::com_ptr<IMFMediaBuffer> buffer;
        THROW_IF_FAILED(MFCreateMemoryBuffer(bytes, buffer.put()));
        BYTE* destination = nullptr;
        THROW_IF_FAILED(buffer->Lock(&destination, nullptr, nullptr));
        memcpy(destination, data.data(), bytes);
        THROW_IF_FAILED(buffer->Unlock());
        THROW_IF_FAILED(buffer->SetCurrentLength(bytes));
        wil::com_ptr<IMFSample> sample;
        THROW_IF_FAILED(MFCreateSample(sample.put()));
        THROW_IF_FAILED(sample->AddBuffer(buffer.get()));
        if (m_converter)
        {
            Stamp(sample.get(), m_sourceRate, m_stride, m_sourceFrames);
            Process(m_converter.get(), sample.get(), [this](IMFSample* pcm) { Encode(pcm); });
        }
        else
        {
            Encode(sample.get());
        }
        data = data.subspan(bytes);
    }
}

void Mp3Encoder::Encode(IMFSample* pcm)
{
    if (pcm) Stamp(pcm, m_rate, 2 * m_channels, m_encodedFrames);
    Process(m_encoder.get(), pcm, [this](IMFSample* encoded) { WriteOutput(encoded); });
}

void Mp3Encoder::WriteOutput(IMFSample* encoded)
{
    wil::com_ptr<IMFMediaBuffer> buffer;
    THROW_IF_FAILED(encoded->ConvertToContiguousBuffer(buffer.put()));
    BYTE* data = nullptr;
    DWORD length = 0;
    THROW_IF_FAILED(buffer->Lock(&data, nullptr, &length));
    auto unlock = wil::scope_exit([&] { buffer->Unlock(); });
    THROW_HR_IF(MF_E_INVALID_STREAM_DATA, !length);

    auto bytes = std::span<const uint8_t>(data, length);
    while (!bytes.empty())
    {
        if (m_payloadRemaining)
        {
            const auto count = std::min(m_payloadRemaining, bytes.size());
            bytes = bytes.subspan(count);
            m_payloadRemaining -= count;
            continue;
        }
        m_header[m_headerBytes++] = bytes.front();
        bytes = bytes.subspan(1);
        if (m_headerBytes != sizeof(m_header)) continue;

        constexpr DWORD rates[] = { 44100, 48000, 32000, 0 };
        THROW_HR_IF(MF_E_INVALID_STREAM_DATA,
            m_header[0] != 0xff || (m_header[1] & 0xfe) != 0xfa ||
            (m_header[2] >> 4) != 11 || rates[(m_header[2] >> 2) & 3] != m_rate ||
            ((m_header[3] >> 6) == 3) != (m_channels == 1));
        m_payloadRemaining = 1152 * BytesPerSecond / m_rate + ((m_header[2] >> 1) & 1) - sizeof(m_header);
        m_headerBytes = 0;
        ++m_mpegFrames;
    }
    m_write({ data, length });
}

void Mp3Encoder::Drain()
{
    if (m_converter)
    {
        Process(m_converter.get(), nullptr, [this](IMFSample* pcm) { Encode(pcm); });
    }
    Encode(nullptr);
    THROW_HR_IF(MF_E_INVALID_STREAM_DATA, m_headerBytes || m_payloadRemaining || !m_encodedFrames ||
        m_mpegFrames * 1152 < m_encodedFrames);
}
