/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "AppleDecoderModule.h"

#include <dlfcn.h>

#include "AOMDecoder.h"
#include "AppleATDecoder.h"
#include "AppleVTDecoder.h"
#include "H264.h"
#include "H265.h"
#include "AppleVDADecoder.h"
#include "AppleVDALinker.h"
#include "AppleCMLinker.h"
#include "AppleCVLinker.h"
#include "AppleVTLinker.h"

#include "MP4Decoder.h"
#include "VPXDecoder.h"
#include "VideoUtils.h"
#include "mozilla/Logging.h"
#include "mozilla/StaticPrefs_media.h"
#include "mozilla/gfx/gfxVars.h"

#if APPLE_HAVE_VT
extern "C" {
// Only exists from MacOS 11
extern void VTRegisterSupplementalVideoDecoderIfAvailable(
    CMVideoCodecType codecType) __attribute__((weak_import));
extern Boolean VTIsHardwareDecodeSupported(CMVideoCodecType codecType)
    __attribute__((weak_import));
}
#endif

namespace mozilla {

using media::DecodeSupport;
using media::DecodeSupportSet;
using media::MCSInfo;
using media::MediaCodec;

bool AppleDecoderModule::sIsCoreMediaAvailable = false;
bool AppleDecoderModule::sIsCoreVideoAvailable = false;
bool AppleDecoderModule::sIsVTAvailable = false;
bool AppleDecoderModule::sIsVDAAvailable = false;

#if APPLE_HAVE_VT
static inline CMVideoCodecType GetCMVideoCodecType(const MediaCodec& aCodec) {
  switch (aCodec) {
    case MediaCodec::H264:
      return kCMVideoCodecType_H264;
    case MediaCodec::AV1:
      return kCMVideoCodecType_AV1;
    case MediaCodec::VP9:
      return kCMVideoCodecType_VP9;
    case MediaCodec::HEVC:
      return kCMVideoCodecType_HEVC;
    default:
      return static_cast<CMVideoCodecType>(0);
  }
}
#endif
/* static */
void AppleDecoderModule::Init() {
  if (sInitialized) {
    return;
  }

  //10.7.3 - > 10.7 need these (thanks jya)
#if APPLE_HAVE_VT
  sIsCoreMediaAvailable = AppleCMLinker::Link();
#endif
  sIsCoreVideoAvailable = AppleCVLinker::Link();
  sIsVDAAvailable = AppleVDALinker::Link();
#if APPLE_HAVE_VT
  sIsVTAvailable = AppleVTLinker::Link();
#endif

  // Initialize all values to false first.
  for (auto& support : sCanUseHWDecoder) {
    support = false;
  }

  // H264 HW is supported since 10.6.
  sCanUseHWDecoder[MediaCodec::H264] = CanCreateHWDecoder(MediaCodec::H264);
  // HEVC HW is supported since 10.13.
  if (__builtin_available(macOS 10.13, *)) {
    sCanUseHWDecoder[MediaCodec::HEVC] = CanCreateHWDecoder(MediaCodec::HEVC);
  }
  // VP9 HW is supported since 11.0 on Apple silicon.
  sCanUseHWDecoder[MediaCodec::VP9] =
      RegisterSupplementalDecoder(MediaCodec::VP9) &&
      CanCreateHWDecoder(MediaCodec::VP9);
  // AV1 HW is supported since 14.0 on Apple silicon.
  sCanUseHWDecoder[MediaCodec::AV1] =
      RegisterSupplementalDecoder(MediaCodec::AV1) &&
      CanCreateHWDecoder(MediaCodec::AV1);

  sInitialized = true;
}

nsresult AppleDecoderModule::Startup() {
  if (!sInitialized) {
    return NS_ERROR_FAILURE;
  }
  return NS_OK;
}

// Coded widths, in macroblocks, that NVIDIA VP3/VP4 hardware cannot decode
// (769-784, 849-864, 929-944, 1009-1024, 1793-1808, 1873-1888, 1953-1968
// and 2033-2048 pixels). Verified on a GeForce 9400M under 10.6.8.
static bool IsVDABadWidth(const VideoInfo& aConfig) {
  uint32_t widthInMbs = (uint32_t(aConfig.mImage.width) + 15) / 16;
  SPSData sps;
  if (aConfig.mExtraData &&
      H264::DecodeSPSFromExtraData(aConfig.mExtraData, sps) &&
      sps.pic_width_in_mbs) {
    widthInMbs = sps.pic_width_in_mbs;
  }
  switch (widthInMbs) {
    case 49:
    case 54:
    case 59:
    case 64:
    case 113:
    case 118:
    case 123:
    case 128:
      MOZ_LOG_FMT(sPDMLog, LogLevel::Debug,
                  "AppleVDADecoder: skipping VDA for coded width {} MBs",
                  widthInMbs);
      return true;
    default:
      return false;
  }
}

already_AddRefed<MediaDataDecoder> AppleDecoderModule::CreateVideoDecoder(
    const CreateDecoderParams& aParams) {
  if (Supports(SupportDecoderParams(aParams), nullptr /* diagnostics */)
          .isEmpty()) {
    return nullptr;
  }

  RefPtr<MediaDataDecoder> decoder;

#if APPLE_HAVE_VT
  // VideoToolbox only became the reliable path on Mavericks; through 10.8
  // the VideoDecodeAcceleration path is used instead (UXP parity).
  if(__builtin_available(macOS 10.9, *)) {
  if (IsVideoSupported(aParams.VideoConfig(), aParams.mOptions)) {
    decoder = new AppleVTDecoder(aParams.VideoConfig(), aParams.mImageContainer,
                                 aParams.mOptions, aParams.mKnowsCompositor,
                                 aParams.mTrackingId);
  }
  } else
#endif
  {
      if (!MP4Decoder::IsH264(aParams.VideoConfig().mMimeType) ||
          aParams.mOptions.contains(
              CreateDecoderParams::Option::HardwareDecoderNotAllowed)) {
        return nullptr;
      }
#if defined(XP_MACOSX) && defined(MOZ_LEGACY_MACOS_TARGET)
      // The single VDA callback thread serializes the driver's
      // slice-completion work with the UYVY to BGRA conversion and cannot
      // sustain high frame rates; the shortfall desynchronizes the media
      // clock and presentation freezes. Software decoding keeps those
      // streams smooth.
      if (aParams.mRate.mValue > 48) {
        return nullptr;
      }
#endif
      // NVIDIA VP3/VP4 decoders (GeForce 9400M, 320M, ...) cannot decode
      // H.264 whose coded width falls in certain 16-pixel bands. VDA
      // rejects those streams, and on the 9400M each rejection leaks a
      // driver decode context: after one such failure every later
      // VDADecoderCreate in the process fails with
      // kVDADecoderConfigurationError (-12473), and so does every other
      // process while this one lives. MediaCapabilities probes every
      // rendition of an adaptive stream, so one bad-width rendition would
      // disable hardware decoding for the whole session. Never hand those
      // widths to VDA; let PDMFactory fall through to a software decoder.
      if (IsVDABadWidth(aParams.VideoConfig())) {
        return nullptr;
      }
      RefPtr<AppleVDADecoder> vda(
          new AppleVDADecoder(aParams.VideoConfig(), aParams.mImageContainer,
                              aParams.mOptions, aParams.mKnowsCompositor,
                              aParams.mTrackingId));
      // Probe the hardware session now: a failure here rejects decoder
      // creation and lets PDMFactory fall through to a software decoder,
      // which an Init()-time failure would not.
      if (NS_FAILED(vda->InitializeSession())) {
        return nullptr;
      }
      decoder = std::move(vda);
  }
  return decoder.forget();
}

already_AddRefed<MediaDataDecoder> AppleDecoderModule::CreateAudioDecoder(
    const CreateDecoderParams& aParams) {
  if (Supports(SupportDecoderParams(aParams), nullptr /* diagnostics */)
          .isEmpty()) {
    return nullptr;
  }
#if APPLE_HAVE_VT
  RefPtr<MediaDataDecoder> decoder = new AppleATDecoder(aParams.AudioConfig());
  return decoder.forget();
#else
  return nullptr;
#endif
}

DecodeSupportSet AppleDecoderModule::SupportsMimeType(
    const nsACString& aMimeType, DecoderDoctorDiagnostics* aDiagnostics) const {
  bool checkSupport = (APPLE_HAVE_VT &&
                       aMimeType.EqualsLiteral("audio/mp4a-latm")) ||
      MP4Decoder::IsH264(aMimeType) || VPXDecoder::IsVP9(aMimeType) ||
      AOMDecoder::IsAV1(aMimeType) || MP4Decoder::IsHEVC(aMimeType);
  DecodeSupportSet supportType{};

  if (checkSupport) {
    UniquePtr<TrackInfo> trackInfo = CreateTrackInfoWithMIMEType(aMimeType);
    if (trackInfo && trackInfo->IsAudio()) {
      supportType = DecodeSupport::SoftwareDecode;
    } else if (trackInfo && trackInfo->IsVideo()) {
      supportType = Supports(SupportDecoderParams(*trackInfo), aDiagnostics);
    }
  }

  MOZ_LOG_FMT(sPDMLog, LogLevel::Debug, "Apple decoder {} requested type '{}'",
              supportType.isEmpty() ? "rejects" : "supports",
              PromiseFlatCString(aMimeType).get());
  return supportType;
}

DecodeSupportSet AppleDecoderModule::Supports(
    const SupportDecoderParams& aParams,
    DecoderDoctorDiagnostics* aDiagnostics) const {
  const auto& trackInfo = aParams.mConfig;
  if (trackInfo.IsAudio()) {
    return SupportsMimeType(trackInfo.mMimeType, aDiagnostics);
  }
  const bool checkSupport = trackInfo.GetAsVideoInfo() &&
                            IsVideoSupported(*trackInfo.GetAsVideoInfo());
  DecodeSupportSet dss{};
  if (!checkSupport) {
    return dss;
  }
  const MediaCodec codec =
      MCSInfo::GetMediaCodecFromMimeType(trackInfo.mMimeType);
  if (sCanUseHWDecoder[codec]) {
    dss += DecodeSupport::HardwareDecode;
  }
  switch (codec) {
    case MediaCodec::VP8:
      [[fallthrough]];
    case MediaCodec::VP9:
      if (StaticPrefs::media_rdd_vpx_enabled()) {
        dss += DecodeSupport::SoftwareDecode;
      }
      break;
    default:
      dss += DecodeSupport::SoftwareDecode;
      break;
  }
  return dss;
}

bool AppleDecoderModule::IsVideoSupported(
    const VideoInfo& aConfig,
    const CreateDecoderParams::OptionSet& aOptions) const {
  if (MP4Decoder::IsH264(aConfig.mMimeType)) {
    return true;
  }
  if (MP4Decoder::IsHEVC(aConfig.mMimeType)) {
    return StaticPrefs::media_hevc_enabled();
  }
  if (AOMDecoder::IsAV1(aConfig.mMimeType)) {
    if (!sCanUseHWDecoder[MediaCodec::AV1] ||
        aOptions.contains(
            CreateDecoderParams::Option::HardwareDecoderNotAllowed)) {
      return false;
    }

    // HW AV1 decoder only supports 8 or 10 bit color.
    if (aConfig.mColorDepth != gfx::ColorDepth::COLOR_8 &&
        aConfig.mColorDepth != gfx::ColorDepth::COLOR_10) {
      return false;
    }

    if (aConfig.mColorSpace.isSome()) {
      if (*aConfig.mColorSpace == gfx::YUVColorSpace::Identity) {
        // HW AV1 decoder doesn't support RGB
        return false;
      }
    }

    if (aConfig.mExtraData && aConfig.mExtraData->Length() < 2) {
      return true;  // Assume it's okay.
    }
    // top 3 bits are the profile.
    int profile = aConfig.mExtraData->ElementAt(1) >> 5;
    // 0 is main profile
    return profile == 0;
  }

  if (!VPXDecoder::IsVP9(aConfig.mMimeType) ||
      !sCanUseHWDecoder[MediaCodec::VP9] ||
      aOptions.contains(
          CreateDecoderParams::Option::HardwareDecoderNotAllowed)) {
    return false;
  }
  if (VPXDecoder::IsVP9(aConfig.mMimeType) &&
      aOptions.contains(CreateDecoderParams::Option::LowLatency)) {
    // SVC layers are unsupported, and may be used in low latency use cases
    // (WebRTC).
    return false;
  }
  if (aConfig.HasAlpha()) {
    return false;
  }

  // HW VP9 decoder only supports 8 or 10 bit color.
  if (aConfig.mColorDepth != gfx::ColorDepth::COLOR_8 &&
      aConfig.mColorDepth != gfx::ColorDepth::COLOR_10) {
    return false;
  }

  // See if we have a vpcC box, and check further constraints.
  // HW VP9 Decoder supports Profile 0 & 2 (YUV420)
  if (aConfig.mExtraData && aConfig.mExtraData->Length() < 5) {
    return true;  // Assume it's okay.
  }
  int profile = aConfig.mExtraData->ElementAt(4);

  return profile == 0 || profile == 2;
}

/* static */
bool AppleDecoderModule::CanCreateHWDecoder(const MediaCodec& aCodec) {
  // Check whether HW decode should even be enabled
  if (!gfx::gfxVars::CanUseHardwareVideoDecoding() || XRE_IsUtilityProcess()) {
    return false;
  }


#if !APPLE_HAVE_VT
  // Pre-10.8 SDKs: VideoDecodeAcceleration (H.264) is the only hardware
  // path.
  return aCodec == MediaCodec::H264 && sIsVDAAvailable;
#else
  if (__builtin_available(macOS 10.13, *)) {
      if (!VTIsHardwareDecodeSupported) {
        return false;
      }
  if (!VTIsHardwareDecodeSupported(GetCMVideoCodecType(aCodec))) {
    return false;
  }
  }

  // H264 hardware decoding has been supported since macOS 10.6 on most Intel
  // GPUs (Sandy Bridge and later, 2011). If VTIsHardwareDecodeSupported is
  // already true, there's no need for further verification.
  if (aCodec == MediaCodec::H264) {
    return true;
  }

  // Build up a fake extradata to create an actual decoder to verify
  VideoInfo info(1920, 1080);
  if (aCodec == MediaCodec::AV1) {
    info.mMimeType = "video/av1";
    bool hasSeqHdr;
    AOMDecoder::AV1SequenceInfo seqInfo;
    AOMDecoder::OperatingPoint op;
    seqInfo.mOperatingPoints.AppendElement(op);
    seqInfo.mImage = {1920, 1080};
    AOMDecoder::WriteAV1CBox(seqInfo, info.mExtraData, hasSeqHdr);
  } else if (aCodec == MediaCodec::VP9) {
    info.mMimeType = "video/vp9";
    VPXDecoder::GetVPCCBox(info.mExtraData, VPXDecoder::VPXStreamInfo());
  } else if (aCodec == MediaCodec::HEVC) {
    // Although HEVC hardware decoding is supported starting with macOS 10.13
    // and we only support macOS 10.15+, Intel GPUs (Skylake and later, 2015)
    // that support HEVC are not old enough to skip verification.
    info.mMimeType = "video/hevc";
    info.mExtraData = H265::CreateFakeExtraData();
  }

  RefPtr<AppleVTDecoder> decoder =
      new AppleVTDecoder(info, nullptr, {}, nullptr, Nothing());
  auto release = MakeScopeExit([&]() { decoder->Shutdown(); });
  if (NS_FAILED(decoder->InitializeSession())) {
    MOZ_LOG_FMT(sPDMLog, LogLevel::Debug,
                "Failed to initializing VT HW decoder session");
    return false;
  }
  nsAutoCString failureReason;
  bool hwSupport = decoder->IsHardwareAccelerated(failureReason);
  if (!hwSupport) {
    MOZ_LOG_FMT(sPDMLog, LogLevel::Debug, "VT decoder failed to use HW : '{}'",
                failureReason.get());
  }
  return hwSupport;
#endif  // APPLE_HAVE_VT
}

/* static */
bool AppleDecoderModule::RegisterSupplementalDecoder(const MediaCodec& aCodec) {
#if defined(XP_MACOSX) && APPLE_HAVE_VT
  static bool sRegisterIfAvailable = [&]() {
    if (__builtin_available(macos 11.0, *)) {
      VTRegisterSupplementalVideoDecoderIfAvailable(
          GetCMVideoCodecType(aCodec));
      return true;
    }
    return false;
  }();
  return sRegisterIfAvailable;
#else  // iOS
  return false;
#endif
}

/* static */
already_AddRefed<PlatformDecoderModule> AppleDecoderModule::Create() {
  return MakeAndAddRef<AppleDecoderModule>();
}

}  // namespace mozilla
