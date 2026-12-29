// SPDX-License-Identifier: GPL-2.0-or-later
//
// VSH-only libraries with no implementation on a path PSPC walks: export their NIDs as stubs
// (unimplemented calls log once and return 0) so imports resolve instead of warning at load
// (docs/vsh-boot.md).
#include "common/common.h"
#include "runtime/hle/hle_wrap.h"
#include "runtime/hle/modules/misc_libs.h"

namespace {
const hle::HleFunction kG729[] = {
	HLESTUB(0x13F1028A, "sceG729DecodeExit"),
	HLESTUB(0x17C11696, "sceG729DecodeInitResource"),
	HLESTUB(0x3489D1F3, "sceG729DecodeCore"),
	HLESTUB(0x55E14F75, "sceG729DecodeInit"),
	HLESTUB(0x5A409D1B, "sceG729EncodeExit"),
	HLESTUB(0x74804D93, "sceG729DecodeReset"),
	HLESTUB(0x890B86AE, "sceG729DecodeTermResource"),
	HLESTUB(0x8C87A2CA, "sceG729EncodeReset"),
	HLESTUB(0x94714D50, "sceG729EncodeTermResource"),
	HLESTUB(0xAA1E5462, "sceG729EncodeInitResource"),
	HLESTUB(0xCFCD367C, "sceG729EncodeInit"),
	HLESTUB(0xDB7259D5, "sceG729EncodeCore"),
};
const hle::HleFunction kUsbCam[] = {
	HLESTUB(0x03ED7A82, "sceUsbCamSetupMic"),
	HLESTUB(0x08AEE98A, "sceUsbCamSetMicGain"),
	HLESTUB(0x09C26C7E, "sceUsbCamSetContrast"),
	HLESTUB(0x0A41A298, "sceUsbCamSetupStillEx"),
	HLESTUB(0x11A1F128, "sceUsbCamGetAutoImageReverseState"),
	HLESTUB(0x17F7B2FB, "sceUsbCamSetupVideo"),
	HLESTUB(0x1A46CFE7, "sceUsbCamStillPollInputEnd"),
	HLESTUB(0x1D686870, "sceUsbCamSetEvLevel"),
	HLESTUB(0x1E958148, "sceUsbCamIoctl"),
	HLESTUB(0x2BCD50C0, "sceUsbCamGetEvLevel"),
	HLESTUB(0x2E930264, "sceUsbCamSetupMicEx"),
	HLESTUB(0x36636925, "sceUsbCamReadMicBlocking"),
	HLESTUB(0x383E9FA8, "sceUsbCamGetSaturation"),
	HLESTUB(0x3DC0088E, "sceUsbCamReadMic"),
	HLESTUB(0x3F0CF289, "sceUsbCamSetupStill"),
	HLESTUB(0x41E73E95, "sceUsbCamPollReadVideoFrameEnd"),
	HLESTUB(0x41EE8797, "sceUsbCamUnregisterLensRotationCallback"),
	HLESTUB(0x4C34F553, "sceUsbCamGetLensDirection"),
	HLESTUB(0x4F3D84D5, "sceUsbCamSetBrightness"),
	HLESTUB(0x5145868A, "sceUsbCamStopMic"),
	HLESTUB(0x574A8C3F, "sceUsbCamStartVideo"),
	HLESTUB(0x5778B452, "sceUsbCamGetMicDataLength"),
	HLESTUB(0x61BE5CAC, "sceUsbCamStillInputBlocking"),
	HLESTUB(0x622F83CC, "sceUsbCamSetSharpness"),
	HLESTUB(0x6784E6A8, "sceUsbCamSetAntiFlicker"),
	HLESTUB(0x6CF32CB9, "sceUsbCamStopVideo"),
	HLESTUB(0x6E205974, "sceUsbCamSetSaturation"),
	HLESTUB(0x70F522C5, "sceUsbCamGetBrightness"),
	HLESTUB(0x7563AFA1, "sceUsbCamStillWaitInputEnd"),
	HLESTUB(0x7DAC0C71, "sceUsbCamReadVideoFrameBlocking"),
	HLESTUB(0x82A64030, "sceUsbCamStartMic"),
	HLESTUB(0x951BEDF5, "sceUsbCamSetReverseMode"),
	HLESTUB(0x95F8901E, "sceUsbCamGetFwUpdateResult"),
	HLESTUB(0x994471E0, "sceUsbCamGetImageEffectMode"),
	HLESTUB(0x99D86281, "sceUsbCamReadVideoFrame"),
	HLESTUB(0x9E8AAF8D, "sceUsbCamGetZoom"),
	HLESTUB(0xA063A957, "sceUsbCamGetContrast"),
	HLESTUB(0xA720937C, "sceUsbCamStillCancelInput"),
	HLESTUB(0xAA7D94BA, "sceUsbCamGetAntiFlicker"),
	HLESTUB(0xB048A67D, "sceUsbCamWaitReadMicEnd"),
	HLESTUB(0xC484901F, "sceUsbCamSetZoom"),
	HLESTUB(0xC72ED6D3, "sceUsbCamEnterFwUpdateMode"),
	HLESTUB(0xCFE9E999, "sceUsbCamSetupVideoEx"),
	HLESTUB(0xD293A100, "sceUsbCamRegisterLensRotationCallback"),
	HLESTUB(0xD4876173, "sceUsbCamSetImageEffectMode"),
	HLESTUB(0xD5279339, "sceUsbCamGetReverseMode"),
	HLESTUB(0xD865997B, "sceUsbCamSetResolution"),
	HLESTUB(0xDF9D0C92, "sceUsbCamGetReadVideoFrameSize"),
	HLESTUB(0xE5959C36, "sceUsbCamStillGetInputLength"),
	HLESTUB(0xF8847F60, "sceUsbCamPollReadMicEnd"),
	HLESTUB(0xF90B2293, "sceUsbCamWaitReadVideoFrameEnd"),
	HLESTUB(0xF93C4669, "sceUsbCamAutoImageReverseSW"),
	HLESTUB(0xFB0A6C5D, "sceUsbCamStillInput"),
	HLESTUB(0xFDB68C23, "sceUsbCamGetSharpness"),
};
const hle::HleFunction kMlnBridge[] = {
	HLESTUB(0x0398DEFF, "sceMlnBridge_msapp_0398DEFF"),
	HLESTUB(0x3811BA77, "sceMlnBridge_msapp_3811BA77"),
	HLESTUB(0x494B3B0B, "sceMlnBridge_msapp_494B3B0B"),
	HLESTUB(0x7AD66017, "sceMlnBridge_msapp_7AD66017"),
	HLESTUB(0xCC6037D7, "sceMlnBridge_msapp_CC6037D7"),
	HLESTUB(0xD527DEB0, "sceMlnBridge_msapp_D527DEB0"),
	HLESTUB(0xF02B9478, "sceMlnBridge_msapp_F02B9478"),
};
const hle::HleFunction kMlnBridgeDriver[] = {
	HLESTUB(0x0ED6A564, "sceMlnBridge_msapp_driver_0ED6A564"),
	HLESTUB(0xC41F1B67, "sceMlnBridge_msapp_driver_C41F1B67"),
};
}  // namespace

void Register_VshStubLibraries() {
	hle::RegisterModule("sceG729", kG729);
	hle::RegisterModule("sceUsbCam", kUsbCam);
	hle::RegisterModule("sceUsbCam_driver", kUsbCam);
	hle::RegisterModule("sceMlnBridge_msapp", kMlnBridge);
	hle::RegisterModule("sceMlnBridge_msapp_driver", kMlnBridgeDriver);
}
