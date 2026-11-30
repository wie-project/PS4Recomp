#ifndef PS4_PAD_H
#define PS4_PAD_H

#include <stdint.h>
#include <stddef.h>
#include "recomp_runtime.h"
#include "ps4_pad_touch.h"

#define ORBIS_PAD_BUTTON_L3        0x0002
#define ORBIS_PAD_BUTTON_R3        0x0004
#define ORBIS_PAD_BUTTON_OPTIONS   0x0008
#define ORBIS_PAD_BUTTON_UP        0x0010
#define ORBIS_PAD_BUTTON_RIGHT     0x0020
#define ORBIS_PAD_BUTTON_DOWN      0x0040
#define ORBIS_PAD_BUTTON_LEFT      0x0080
#define ORBIS_PAD_BUTTON_L2        0x0100
#define ORBIS_PAD_BUTTON_R2        0x0200
#define ORBIS_PAD_BUTTON_L1        0x0400
#define ORBIS_PAD_BUTTON_R1        0x0800
#define ORBIS_PAD_BUTTON_TRIANGLE  0x1000
#define ORBIS_PAD_BUTTON_CIRCLE    0x2000
#define ORBIS_PAD_BUTTON_CROSS     0x4000
#define ORBIS_PAD_BUTTON_SQUARE    0x8000
#define ORBIS_PAD_BUTTON_TOUCH_PAD 0x100000


typedef struct vec_float3 {
    float x;
    float y;
    float z;
} vec_float3;

typedef struct vec_float4 {
    float x;
    float y;
    float z;
    float w;
} vec_float4;

typedef struct stick {
    uint8_t x;
    uint8_t y;
} stick;

typedef struct analog {
    uint8_t l2;
    uint8_t r2;
} analog;

typedef struct OrbisPadData {
    uint32_t buttons;
    stick leftStick;
    stick rightStick;
    analog analogButtons;
    uint16_t padding;
    vec_float4 quat;  // orientation, 0x0C
    vec_float3 acell; // acceleration (g), 0x1C
    vec_float3 vel;   // angular velocity (rad/s), 0x28
    OrbisPadTouchData touch;
    uint8_t connected;
    uint64_t timestamp;
    uint8_t ext[16];
    uint8_t count;
    uint8_t unknown[15];
} OrbisPadData;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OrbisPadColor {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} OrbisPadColor;

typedef struct OrbisPadVibrationParam {
    uint8_t largeMotor;
    uint8_t smallMotor;
} OrbisPadVibrationParam;

#define ORBIS_PAD_ERROR_INVALID_ARG    ((int32_t)0x80920001)
#define ORBIS_PAD_ERROR_INVALID_HANDLE ((int32_t)0x80920003)

#define ORBIS_PAD_CONNECTION_TYPE_LOCAL 0
#define ORBIS_PAD_DEVICE_CLASS_STANDARD 0

// ScePadControllerInformation (28 bytes). Uncharted 4 reads connectionType (1 = remote play,
// which remaps L2/R2/L3/R3) whenever connectedCount in the pad data changes.
typedef struct OrbisPadControllerInformation {
    float touchPadPixelDensity;
    uint16_t touchPadResolutionX;
    uint16_t touchPadResolutionY;
    uint8_t deadZoneLeft;
    uint8_t deadZoneRight;
    uint8_t connectionType;
    uint8_t connectedCount;
    uint8_t connected;
    uint8_t pad0[3];
    int32_t deviceClass;
    uint8_t reserve[8];
} OrbisPadControllerInformation;

typedef struct OrbisPadExtendedControllerInformation {
    OrbisPadControllerInformation base;
    uint16_t padType1;
    uint16_t padType2;
    uint8_t capability;
    union {
        uint8_t quantityOfSelectorSwitch;
        int32_t maxPhysicalWheelAngle;
        uint8_t data[8];
    };
} OrbisPadExtendedControllerInformation;

_Static_assert(sizeof(OrbisPadControllerInformation) == 28, "ScePadControllerInformation is 28 bytes");
_Static_assert(sizeof(OrbisPadData) == 120, "ScePadData is 120 bytes");
_Static_assert(offsetof(OrbisPadData, touch) == 0x34 && offsetof(OrbisPadData, touch.touch) == 0x3C,
               "ScePadData.touchData at 0x34, its touch points at 0x3C");

int32_t scePadInit(void);
int32_t scePadOpen(int32_t userID, int32_t type, int32_t index, void *param);
int32_t scePadClose(int32_t handle);
int32_t scePadReadState(int32_t handle, OrbisPadData *data);
int32_t scePadRead(int32_t handle, OrbisPadData *data, int32_t count);
int32_t scePadGetHandle(int32_t userID, int32_t type, int32_t index);
int32_t scePadSetMotionSensorState(int32_t handle, int32_t bEnable);
int32_t scePadSetTiltCorrectionState(int32_t handle, int32_t bEnable);
int32_t scePadSetAngularVelocityDeadbandState(int32_t handle, int32_t bEnable);
int32_t scePadResetLightBar(int32_t handle);
int32_t scePadResetOrientation(int32_t handle);
int32_t scePadSetLightBar(int32_t handle, const OrbisPadColor *pParam);
int32_t scePadSetVibration(int32_t handle, const OrbisPadVibrationParam *pParam);
int32_t scePadDeviceClassGetExtendedInformation(int32_t handle, void *pExtInfo);
int32_t scePadDeviceClassParseData(int32_t handle, const OrbisPadData *pData, void *pDeviceClassData);
int32_t scePadEnableSpecificDeviceClass(int32_t deviceClass);
int32_t scePadGetControllerInformation(int32_t handle, OrbisPadControllerInformation *info);

int32_t scePadOpenExt(int32_t userId, int32_t type, int32_t index, const void *param);
int32_t scePadOutputReport(int32_t handle, uint8_t reportId, void *buffer, size_t size);
int32_t scePadGetExtControllerInformation(int32_t handle, OrbisPadExtendedControllerInformation *info);
int32_t scePadGetFeatureReport(int32_t handle, uint8_t reportId, void *buffer, size_t size);
int32_t sceKernelGetOpenPsId(void *psId);

// Host input helper (called by window event pump)
void ps4_pad_handle_key(unsigned short keyCode, int isDown);
// A modifier key (Shift, Option) changed: keyCode is the key, modifierFlags the new NSEvent flags.
void ps4_pad_handle_flags(unsigned short keyCode, uintptr_t modifierFlags);
// Releases every held key, for when the game window loses the keyboard focus.
void ps4_pad_release_keys(void);

// Guest ABI shims
void shim_scePadInit(GuestContext *ctx);
void shim_scePadOpen(GuestContext *ctx);
void shim_scePadClose(GuestContext *ctx);
void shim_scePadReadState(GuestContext *ctx);
void shim_scePadRead(GuestContext *ctx);
void shim_scePadGetHandle(GuestContext *ctx);
void shim_scePadSetMotionSensorState(GuestContext *ctx);
void shim_scePadSetTiltCorrectionState(GuestContext *ctx);
void shim_scePadSetAngularVelocityDeadbandState(GuestContext *ctx);
void shim_scePadResetLightBar(GuestContext *ctx);
void shim_scePadResetOrientation(GuestContext *ctx);
void shim_scePadSetLightBar(GuestContext *ctx);
void shim_scePadSetVibration(GuestContext *ctx);
void shim_scePadDeviceClassGetExtendedInformation(GuestContext *ctx);
void shim_scePadDeviceClassParseData(GuestContext *ctx);
void shim_scePadEnableSpecificDeviceClass(GuestContext *ctx);
void shim_scePadGetControllerInformation(GuestContext *ctx);
void shim_scePadOpenExt(GuestContext *ctx);
void shim_scePadOutputReport(GuestContext *ctx);
void shim_scePadGetExtControllerInformation(GuestContext *ctx);
void shim_scePadGetFeatureReport(GuestContext *ctx);
void shim_sceKernelGetOpenPsId(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_PAD_H
