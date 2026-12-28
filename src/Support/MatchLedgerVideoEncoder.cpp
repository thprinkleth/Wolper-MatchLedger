#include "Support/MatchLedgerVideoEncoder.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>

#include <cstring>
#include <utility>

namespace MatchLedger::VideoFile {
    using Microsoft::WRL::ComPtr;

    namespace {

        LONGLONG TimeOfFrame(int frame, int framesPerSecond) {
            constexpr LONGLONG TicksPerSecond = 10'000'000;
            return frame * TicksPerSecond / framesPerSecond;
        }

        HRESULT MakeType(const GUID& subtype, const Format& format, ComPtr<IMFMediaType>& type) {
            HRESULT result = MFCreateMediaType(&type);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_SUBTYPE, subtype);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (SUCCEEDED(result)) result = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(format.width), static_cast<UINT32>(format.height));
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(format.framesPerSecond), 1);
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            return result;
        }

        // An encoder that doesn't take one still encodes.
        void Set(ICodecAPI* settings, const GUID& name, UINT32 value) {
            if (!settings) return;
            VARIANT held{};
            held.vt = VT_UI4;
            held.ulVal = value;
            settings->SetValue(&name, &held);
        }

        std::vector<ComPtr<IMFActivate>> Encoders(bool hardware) {
            const MFT_REGISTER_TYPE_INFO from{MFMediaType_Video, MFVideoFormat_NV12}, to{MFMediaType_Video, MFVideoFormat_H264};
            const UINT32 kind = hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT;
            IMFActivate** found = nullptr;
            UINT32 count = 0;
            if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kind | MFT_ENUM_FLAG_SORTANDFILTER, &from, &to, &found, &count))) return {};
            std::vector<ComPtr<IMFActivate>> encoders(count);
            for (UINT32 i = 0; i < count; ++i)
                encoders[i].Attach(found[i]);
            CoTaskMemFree(found);
            return encoders;
        }

    } // namespace

    ComPtr<IMFSample> SampleOf(std::span<const std::byte> content, int frame, int framesPerSecond) {
        const auto bytes = static_cast<DWORD>(content.size());
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&data, nullptr, nullptr))) return nullptr;
        std::memcpy(data, content.data(), bytes);
        buffer->Unlock();
        buffer->SetCurrentLength(bytes);

        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(buffer.Get()))) return nullptr;
        const LONGLONG at = TimeOfFrame(frame, framesPerSecond);
        sample->SetSampleTime(at);
        sample->SetSampleDuration(TimeOfFrame(frame + 1, framesPerSecond) - at);
        return sample;
    }

    std::unique_ptr<Encoder> Encoder::Open(const Format& format, int framesPerKey, bool hardware) {
        for (const auto& source : Encoders(hardware)) {
            std::unique_ptr<Encoder> encoder(new Encoder());
            encoder->source_ = source;
            encoder->framesPerSecond_ = format.framesPerSecond;
            if (SUCCEEDED(encoder->Start(format, framesPerKey))) return encoder;
        }
        return nullptr;
    }

    Encoder::~Encoder() {
        if (source_) source_->ShutdownObject();
    }

    HRESULT Encoder::Start(const Format& format, int framesPerKey) {
        HRESULT result = source_->ActivateObject(IID_PPV_ARGS(&transform_));
        if (FAILED(result)) return result;
        ComPtr<IMFAttributes> attributes;
        UINT32 besideCaller = FALSE;
        if (SUCCEEDED(transform_->GetAttributes(&attributes))) attributes->GetUINT32(MF_TRANSFORM_ASYNC, &besideCaller);
        if (besideCaller) {
            result = attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (SUCCEEDED(result)) result = transform_.As(&events_);
            if (FAILED(result)) return result;
        }

        // A steady rate, so the file's size can be told ahead.
        transform_.As(&settings_);
        Set(settings_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        Set(settings_.Get(), CODECAPI_AVEncCommonMeanBitRate, format.bitsPerSecond);
        Set(settings_.Get(), CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(framesPerKey));

        ComPtr<IMFMediaType> encoded;
        result = MakeType(MFVideoFormat_H264, format, encoded);
        if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_AVG_BITRATE, format.bitsPerSecond);
        if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        if (SUCCEEDED(result)) result = transform_->SetOutputType(0, encoded.Get(), 0);
        ComPtr<IMFMediaType> pictures;
        if (SUCCEEDED(result)) result = MakeType(MFVideoFormat_NV12, format, pictures);
        if (SUCCEEDED(result)) result = pictures->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(format.width));
        if (SUCCEEDED(result)) result = transform_->SetInputType(0, pictures.Get(), 0);
        if (SUCCEEDED(result)) result = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (SUCCEEDED(result)) result = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return result;
    }

    HRESULT Encoder::Give(const Picture& picture) {
        const auto sample = SampleOf(std::as_bytes(std::span(picture.content)), picture.frame, framesPerSecond_);
        if (!sample) return E_OUTOFMEMORY;
        if (picture.key) Set(settings_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
        return transform_->ProcessInput(0, sample.Get(), 0);
    }

    HRESULT Encoder::TakeOne(const Encoded& encoded) {
        MFT_OUTPUT_STREAM_INFO info{};
        HRESULT result = transform_->GetOutputStreamInfo(0, &info);
        if (FAILED(result)) return result;
        ComPtr<IMFSample> room;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            ComPtr<IMFMediaBuffer> buffer;
            result = MFCreateMemoryBuffer(info.cbSize, &buffer);
            if (SUCCEEDED(result)) result = MFCreateSample(&room);
            if (SUCCEEDED(result)) result = room->AddBuffer(buffer.Get());
            if (FAILED(result)) return result;
        }

        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = room.Get();
        DWORD status = 0;
        result = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (!room) room.Attach(output.pSample);
        if (result == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> changed;
            result = transform_->GetOutputAvailableType(0, 0, &changed);
            return SUCCEEDED(result) ? transform_->SetOutputType(0, changed.Get(), 0) : result;
        }

        if (SUCCEEDED(result)) encoded(std::move(room));
        return result;
    }

    HRESULT Encoder::RunInTurn(const NextPicture& next, const Encoded& encoded) {
        const auto takeAll = [&] {
            HRESULT result = S_OK;
            while (SUCCEEDED(result))
                result = TakeOne(encoded);
            return result == MF_E_TRANSFORM_NEED_MORE_INPUT ? S_OK : result;
        };

        while (const Picture* const picture = next()) {
            HRESULT result = Give(*picture);
            if (SUCCEEDED(result)) result = takeAll();
            if (FAILED(result)) return result;
        }

        const HRESULT result = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        return SUCCEEDED(result) ? takeAll() : result;
    }

    HRESULT Encoder::RunByEvents(const NextPicture& next, const Encoded& encoded) {
        bool ending = false;
        while (true) {
            ComPtr<IMFMediaEvent> event;
            MediaEventType kind = MEUnknown;
            HRESULT result = events_->GetEvent(0, &event);
            if (SUCCEEDED(result)) result = event->GetType(&kind);
            if (SUCCEEDED(result) && kind == MEError) result = E_FAIL;
            if (FAILED(result)) return result;

            if (kind == METransformDrainComplete) return S_OK;
            if (kind == METransformHaveOutput) {
                result = TakeOne(encoded);
            } else if (kind == METransformNeedInput && !ending) {
                const Picture* const picture = next();
                ending = !picture;
                result = picture ? Give(*picture) : transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            }
            if (FAILED(result)) return result;
        }
    }

    bool Encoder::Run(const NextPicture& next, const Encoded& encoded) {
        return SUCCEEDED(events_ ? RunByEvents(next, encoded) : RunInTurn(next, encoded));
    }

    ComPtr<IMFMediaType> Encoder::Type() const {
        ComPtr<IMFMediaType> type;
        transform_->GetOutputCurrentType(0, &type);
        return type;
    }

} // namespace MatchLedger::VideoFile
