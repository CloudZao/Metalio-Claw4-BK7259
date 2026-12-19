// Copyright 2025-2026 Beken
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/*
 * OV2710 MIPI CSI sensor driver for BK7259 (project-level component).
 *
 * Structure follows the official project-level GC02M1 driver
 * (bk_gc02m1_sensor/csi_gc02m1.c). Hardware facts for OV2710 come from the
 * ESP32-P4 reference project's esp_cam_sensor driver (espressif
 * esp-video-components, esp_cam_sensor/sensors/ov2710, v2.3.0):
 *   - SCCB 7-bit addr 0x36 (write 0x6C), 16-bit reg / 8-bit data
 *   - chip id {0x300A, 0x300B} = {0x27, 0x10}
 *   - 24 MHz XCLK, 1-lane MIPI, RAW10 (CSI-2 DT 0x2B), BGGR
 *   - 1920x1080 @ 25fps: PCLK 80 MHz, HTS 2420, VTS 1322
 *   - stream on/off via 0x3008 = 0x02 / 0x42
 *   - exposure {0x3500[3:0],0x3501,0x3502[7:4]} in 1/16-line units
 *   - gain {0x350A[0],0x350B}: gain = (1 + L[3:0]/16) * 2^(H[0]+L[4]+L[5]+L[6]+L[7])
 *
 * Board wiring (小智AI 3.95寸 V1.0 schematic):
 *   CSI_RST = GPIO31 (active low), CAM_PWDN = GPIO49 (LOW = on, "0为开，1为关"),
 *   CSI_MCLK = GPIO59 (24 MHz CLK_AUXS_CIS), SCCB = SW I2C on GPIO70/71,
 *   sensor power from the SX_3V3 rail (GPIO51, shared with the display).
 */

#include <os/os.h>
#include <os/mem.h>
#include <components/bk_csi_camera_types.h>
#include <driver/mipi_csi.h>
#include <components/bk_camera_sensor.h>
#include <avdk_check.h>

#include <vsi_list.h>
#include <driver/isp_types.h>
#include <components/bk_isp_camera_types.h>

#include <driver/gpio.h>
#include <driver/gpio_types.h>
#include "gpio_driver.h"

#define OV2710_WRITE_ADDRESS (0x6C)
#define OV2710_READ_ADDRESS  (0x6D)
#define CHIP_ID_ADDR_HB (0x300A)
#define CHIP_ID_ADDR_LB (0x300B)
#define CHIP_ID_VAL_HB  (0x27)
#define CHIP_ID_VAL_LB  (0x10)

#define OV2710_REG_END   (0xFFFF)
#define OV2710_REG_DELAY (0xFFFE)

/* 1920x1080 @ 25fps: PCLK = HTS * VTS * fps = 2420 * 1322 * 25 = 80 MHz */
#define OV2710_HTS   (2420)
#define OV2710_VTS   (1322)
#define OV2710_FPS   (25)
#define OV2710_PCLK  (OV2710_HTS * OV2710_VTS * OV2710_FPS)

#define WIN_MAX_X 1920
#define WIN_MAX_Y 1080

#define UINT16_HB(x) (((x) >> 8) & 0xFF)
#define UINT16_LB(x) ((x) & 0xFF)

#define TAG "ov2710"

#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGW(...) BK_LOGW(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)
#define LOGD(...) BK_LOGD(TAG, ##__VA_ARGS__)

#define OV2710_CSI_BASE 0x4c050000U

static inline void ov2710_csi_set_lane_num(uint8_t lane_num)
{
    uint32_t reg_val = (lane_num <= 1) ? 0U : (uint32_t)(lane_num - 1);
    *(volatile uint32_t *)(OV2710_CSI_BASE + 0x04U) = reg_val;
}

//#####################################################################################################
/* Verisilicon ISP sensor object (AE plumbing) */
#if 1

#include "vsios_i2c.h"
#include "vsi_comm_video.h"
#include "vsi_comm_isp.h"
#include "vsi_comm_sns.h"
#include "mpi_isp_calib.h"
#include "ov2710_1080p_calib.h"

/* Donor calib: SC3336 BGGR10 table vendored as ov2710_1080p_calib.h */
#define OV2710_1920x1080_CalibParam SC3336_2304x1296_CalibParam

/* No PSRAM in this project (yet): the ~20KB mutable calib copy comes from the
 * AP heap. Revisit when PSRAM is enabled for the ISP frame pipeline. */
#define OV2710_CALIB_MALLOC(sz) os_malloc(sz)
#define OV2710_CALIB_FREE(p)    os_free(p)

#define OV2710_REG_BYTE_NUM  2
#define OV2710_DATA_BYTE_NUM 1

#define OV2710_REG_EXPOSURE_H 0x3500
#define OV2710_REG_EXPOSURE_M 0x3501
#define OV2710_REG_EXPOSURE_L 0x3502
#define OV2710_REG_GAIN_H     0x350A
#define OV2710_REG_GAIN_L     0x350B
#define OV2710_REG_VTS_H      0x380E
#define OV2710_REG_VTS_L      0x380F
#define OV2710_REG_STREAM     0x3008
#define OV2710_REG_MIRROR_FLIP 0x3818
#define OV2710_MIRROR_BIT     (1U << 6)
#define OV2710_VFLIP_BIT      (1U << 5)

enum OV2710_REG_INDEX {
    REG_EXP_H   = 0,
    REG_EXP_M   = 1,
    REG_EXP_L   = 2,
    REG_GAIN_H  = 3,
    REG_GAIN_L  = 4,
    REG_VTS_H   = 5,
    REG_VTS_L   = 6,
};

#define OV2710_1080P25_LINEAR_MODE (0)

typedef struct vsiOV2710_DEVICE_S {
    vsi_u8_t i2cBus;
    vsios_i2c_attr_t i2cAttr;
    ISP_SNS_MODE_S snsMode;
    vsi_u8_t snsModeId;
    vsi_bool_t stream;
    AE_SNS_DEFAULT_S aeDefault;
    ISP_SNS_REGS_INFO_S snsRegsInfo;
} OV2710_DEVICE_S;

static OV2710_DEVICE_S *OV2710Dev[ISP_DEV_CNT][ISP_PORT_CNT] = {0};

static ISP_CALIB_DATA_S * OV2710_1920x1080_CalibParam_dynamic = NULL;

static OV2710_DEVICE_S *OV2710_GetSensorDev(ISP_PORT IspPort)
{
    if (OV2710Dev[IspPort.devId][IspPort.portId] == NULL)
    {
        OV2710Dev[IspPort.devId][IspPort.portId] = os_malloc(sizeof(OV2710_DEVICE_S));
        if (OV2710Dev[IspPort.devId][IspPort.portId] == NULL)
        {
            LOGE("%s %d OV2710Dev[%d][%d] malloc failed \r\n", __func__, __LINE__, IspPort.devId, IspPort.portId);
            return NULL;
        }
        os_memset(OV2710Dev[IspPort.devId][IspPort.portId], 0 , sizeof(OV2710_DEVICE_S));
    }

    return OV2710Dev[IspPort.devId][IspPort.portId];
}

static int OV2710_SetStream(ISP_PORT IspPort, vsi_bool_t stream);

static int OV2710_InitRegInfo(ISP_PORT IspPort)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pOV2710Dev->snsRegsInfo;
    pSnsRegsInfo->snsDev = pOV2710Dev->i2cBus;

    pSnsRegsInfo->addrByteNum = pOV2710Dev->i2cAttr.reg_bytes;
    pSnsRegsInfo->dataByteNum = pOV2710Dev->i2cAttr.data_bytes;
    pSnsRegsInfo->slaveAddr   = pOV2710Dev->i2cAttr.slave_addr;
    /* Exp + gain only. Do not expose VTS: VSI would rewrite 0x380e/f every
     * AE tick (data starts at 0) and stretch the frame off 25 fps. */
    pSnsRegsInfo->regCnt = 5;
    pSnsRegsInfo->delayMax = 2;

    pSnsRegsInfo->snsData[REG_EXP_H].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_EXP_H].regAddr = OV2710_REG_EXPOSURE_H;
    pSnsRegsInfo->snsData[REG_EXP_M].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_EXP_M].regAddr = OV2710_REG_EXPOSURE_M;
    pSnsRegsInfo->snsData[REG_EXP_L].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_EXP_L].regAddr = OV2710_REG_EXPOSURE_L;

    pSnsRegsInfo->snsData[REG_GAIN_H].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_GAIN_H].regAddr = OV2710_REG_GAIN_H;
    pSnsRegsInfo->snsData[REG_GAIN_L].delayFrameNum = 2;
    pSnsRegsInfo->snsData[REG_GAIN_L].regAddr = OV2710_REG_GAIN_L;

    return BK_OK;
}

static int OV2710_Init(ISP_PORT IspPort, vsi_u8_t snsDev)
{
    if (OV2710_1920x1080_CalibParam_dynamic == NULL)
    {
        OV2710_1920x1080_CalibParam_dynamic = OV2710_CALIB_MALLOC(sizeof(OV2710_1920x1080_CalibParam));
        if (OV2710_1920x1080_CalibParam_dynamic == NULL)
        {
            LOGE("Failed to malloc OV2710_1920x1080_CalibParam_dynamic\n");
            return BK_FAIL;
        }
        os_memcpy(OV2710_1920x1080_CalibParam_dynamic, &OV2710_1920x1080_CalibParam, sizeof(OV2710_1920x1080_CalibParam));
    }

    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    int ret;

    os_memset(pOV2710Dev, 0, sizeof(*pOV2710Dev));
    pOV2710Dev->i2cBus              = snsDev;
    pOV2710Dev->i2cAttr.slave_addr  = OV2710_WRITE_ADDRESS;
    pOV2710Dev->i2cAttr.reg_bytes   = OV2710_REG_BYTE_NUM;
    pOV2710Dev->i2cAttr.data_bytes  = OV2710_DATA_BYTE_NUM;
    OV2710_InitRegInfo(IspPort);

    ret = vsios_i2c_sys_init(snsDev);
    if (ret) {
        LOGE("Failed to i2c init %d\n", snsDev);
        return BK_FAIL;
    }

    OV2710_SetStream(IspPort, 0);

    return  BK_OK;
}

static int OV2710_Exit(ISP_PORT IspPort)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);

    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d already exit\n", __func__, __LINE__);
        return BK_OK;
    }

    vsios_i2c_sys_exit(pOV2710Dev->i2cBus);

    if (OV2710_1920x1080_CalibParam_dynamic != NULL)
    {
        OV2710_CALIB_FREE(OV2710_1920x1080_CalibParam_dynamic);
        OV2710_1920x1080_CalibParam_dynamic = NULL;
    }

    os_free(pOV2710Dev);
    OV2710Dev[IspPort.devId][IspPort.portId] = NULL;
    return BK_OK;
}

static int OV2710_WriteReg(ISP_PORT IspPort, vsi_u32_t addr, vsi_u32_t data)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    vsi_u8_t i2cBus = pOV2710Dev->i2cBus;
    vsios_i2c_attr_t *pI2cAttr = &pOV2710Dev->i2cAttr;

    vsios_i2c_write(i2cBus, pI2cAttr, addr, data);

    return  BK_OK;
}

static int OV2710_ReadReg(ISP_PORT IspPort, vsi_u32_t addr, vsi_u32_t *pData)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    vsi_u8_t i2cBus = pOV2710Dev->i2cBus;
    vsios_i2c_attr_t *pI2cAttr = &pOV2710Dev->i2cAttr;

    *pData = vsios_i2c_read(i2cBus, pI2cAttr, addr);

    return  BK_OK;
}

static int OV2710_InitAeDefault(ISP_PORT IspPort)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    AE_SNS_DEFAULT_S *pAeSnsDft = &pOV2710Dev->aeDefault;

    switch (pOV2710Dev->snsModeId) {
        case OV2710_1080P25_LINEAR_MODE:
            pAeSnsDft->fullLinesStd = OV2710_VTS;
            pAeSnsDft->fullLines = pAeSnsDft->fullLinesStd;
            pAeSnsDft->fps = OV2710_FPS * ISP_SNS_FPS_ACCU;
            /* Lock the frame period at the standard VTS: AE may stretch
             * the integration time only within one frame and must raise
             * gain beyond that. The stock cap (fps x VTS = 33050 lines)
             * lets AE trade frame rate for exposure via SlowFrameRate --
             * indoors it slows the sensor to ~16fps and the preview
             * visibly judders ("flicker"). Preview favours fluidity. */
            pAeSnsDft->fullLinesMax = OV2710_VTS;
            pAeSnsDft->linesPer500ms =
                pAeSnsDft->fullLines * pAeSnsDft->fps / (2 * ISP_SNS_FPS_ACCU);

            pAeSnsDft->maxIntLine  = pAeSnsDft->fullLines - 8;
            /* ~10 ms @ 25 fps (1322 lines / 40 ms). Matches calib shutter lock. */
            pAeSnsDft->minIntLine  = 330;
            pAeSnsDft->intLineStep = 1;

            /* gain in 1/64 x units: 1x .. 62x (OV2710 analog gain ceiling) */
            pAeSnsDft->maxAgain  = 3968;
            pAeSnsDft->minAgain  = 64;
            pAeSnsDft->againStep = 1;

            pAeSnsDft->maxDgain  = 1024;
            pAeSnsDft->minDgain  = 1024;
            pAeSnsDft->dgainStep = 1;

            pAeSnsDft->aeTarget = 48;
            pAeSnsDft->dampOver = 0x40;
            pAeSnsDft->dampUnder = 0x40;
            pAeSnsDft->tolerance = 2;
            pAeSnsDft->initExposure = 0x08 * pAeSnsDft->minAgain;
            break;
        default:
            break;
    }

    return BK_OK;
}

static int OV2710_SetMode(ISP_PORT IspPort, ISP_SNS_MODE_S *pSnsMode)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }
    if ((pSnsMode->width == pOV2710Dev->snsMode.width) &&
        (pSnsMode->height == pOV2710Dev->snsMode.height) &&
        (pSnsMode->hdrMode == pOV2710Dev->snsMode.hdrMode) &&
        (pSnsMode->stichMode == pOV2710Dev->snsMode.stichMode)) {
        return BK_OK;
    }
    LOGI("OV2710_SetMode: %d, %d, %d, %d, %d\n", pSnsMode->width, pSnsMode->height, pSnsMode->hdrMode, pSnsMode->stichMode, pSnsMode->fps/ISP_SNS_FPS_ACCU);

    if ((pSnsMode->width  == 1920) &&
        (pSnsMode->height == 1080) &&
        (pSnsMode->hdrMode == HDR_MODE_LINEAR)) {
        os_memcpy(&pOV2710Dev->snsMode, pSnsMode, sizeof(*pSnsMode));
        pOV2710Dev->snsModeId = OV2710_1080P25_LINEAR_MODE;
        OV2710_InitAeDefault(IspPort);
    } else {
        LOGE("OV2710_SetMode: not supported width: %d, height: %d\n", pSnsMode->width, pSnsMode->height);
        return BK_FAIL;
    }

    return BK_OK;
}

static int OV2710_SetStream(ISP_PORT IspPort, vsi_bool_t stream)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    /* Software flag only, same as csi_gc2053. VSI calls this with stream=0
     * from pfnSensorInit during port_init, which sits AFTER set_format and
     * BEFORE EnablePort. Writing 0x3008=0x42 here sleeps the sensor and the
     * MP arm probe then gets 0 frames. Hardware stream is owned by
     * ov2710_stream_on() / ov2710_ctrl cmd 2/3. */
    pOV2710Dev->stream = stream;

    return BK_OK;
}

static int OV2710_SetIspDefault(ISP_PORT IspPort)
{
    VSI_MPI_ISP_SetCalib(IspPort, OV2710_1920x1080_CalibParam_dynamic);

    return BK_OK;
}

static int OV2710_GetAeDefault(ISP_PORT IspPort, AE_SNS_DEFAULT_S *pAeSnsDft)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    os_memcpy(pAeSnsDft, &pOV2710Dev->aeDefault, sizeof(*pAeSnsDft));

    return BK_OK;
}

static int __attribute__((unused)) OV2710_SetFps(ISP_PORT IspPort, vsi_u32_t fps)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    AE_SNS_DEFAULT_S *pAeSnsDft = &pOV2710Dev->aeDefault;
    ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pOV2710Dev->snsRegsInfo;
    vsi_u32_t vts;

    if ((fps > OV2710_FPS * ISP_SNS_FPS_ACCU) || (fps < 10 * ISP_SNS_FPS_ACCU)) {
        return BK_FAIL;
    }

    vts = OV2710_VTS * OV2710_FPS * ISP_SNS_FPS_ACCU / fps;
    vts = (vts >= pAeSnsDft->fullLinesMax) ? pAeSnsDft->fullLinesMax : vts;
    pSnsRegsInfo->snsData[REG_VTS_H].data = ((vts & 0xFF00) >> 8);
    pSnsRegsInfo->snsData[REG_VTS_L].data = (vts & 0xFF);
    pAeSnsDft->fullLines = vts;
    pAeSnsDft->fps = fps;
    pAeSnsDft->maxIntLine = pAeSnsDft->fullLines - 8;
    LOGI("OV2710_SetFps: fullLines: %d, fps: %d, maxIntLine: %d\n", pAeSnsDft->fullLines, pAeSnsDft->fps/ISP_SNS_FPS_ACCU, pAeSnsDft->maxIntLine);

    return BK_OK;
}

static int __attribute__((unused)) OV2710_SlowFrameRate(ISP_PORT IspPort, vsi_u32_t fullLines)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    AE_SNS_DEFAULT_S *pAeSnsDft = &pOV2710Dev->aeDefault;
    ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pOV2710Dev->snsRegsInfo;

    if (fullLines == 0)
    {
        LOGE("OV2710_SlowFrameRate: fullLines is 0\n");
        return BK_FAIL;
    }

    fullLines = (fullLines > pAeSnsDft->fullLinesMax) ? pAeSnsDft->fullLinesMax : fullLines;
    pAeSnsDft->fullLines = fullLines;

    pSnsRegsInfo->snsData[REG_VTS_H].data = ((fullLines & 0xFF00) >> 8);
    pSnsRegsInfo->snsData[REG_VTS_L].data = (fullLines & 0xFF);
    pAeSnsDft->maxIntLine = fullLines - 8;

    return BK_OK;
}

static int OV2710_IntTimeUpdate(ISP_PORT IspPort, vsi_u32_t *pIntLine)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    ISP_SNS_REGS_INFO_S *pSnsRegsInfo = &pOV2710Dev->snsRegsInfo;

    switch(pOV2710Dev->snsModeId) {
        case OV2710_1080P25_LINEAR_MODE:
            /* AEC[19:0] = lines * 16, packed as
             * {0x3500[3:0], 0x3501[7:0], 0x3502[7:4]} */
            pSnsRegsInfo->snsData[REG_EXP_H].data = ((*pIntLine >> 12) & 0x0F);
            pSnsRegsInfo->snsData[REG_EXP_M].data = ((*pIntLine >> 4) & 0xFF);
            pSnsRegsInfo->snsData[REG_EXP_L].data = ((*pIntLine & 0x0F) << 4);
            break;
        default:
            break;
    }

    return BK_OK;
}

/*
 * OV2710 gain registers: gain = (1 + L[3:0]/16) * 2^(H[0]+L[4]+L[5]+L[6]+L[7])
 * i.e. a 5-bit power-of-two chain plus a 1/16 fine step, 1x .. 62x.
 * pAgain uses 1/64 x units (64 = 1x), same convention as csi_sc3336.c.
 */
static void OV2710_CalcGain(vsi_u32_t *pAgain, uint8_t *pGainH, uint8_t *pGainL)
{
    uint32_t g16 = (*pAgain + 2) >> 2;   /* gain * 16, rounded */
    uint8_t e = 0;
    uint8_t f;

    if (g16 < 16) g16 = 16;              /* 1.0x */
    if (g16 > 992) g16 = 992;            /* 62x */

    while (g16 > 31 && e < 5) {
        g16 >>= 1;
        e++;
    }
    f = (uint8_t)(g16 - 16);             /* 0..15 fine step */

    *pGainL = (uint8_t)(((e & 0x0F) << 4) | (f & 0x0F));
    *pGainH = (uint8_t)((e >> 4) & 0x01);

    /* report the exact gain achieved, back in 1/64 x units */
    *pAgain = ((vsi_u32_t)1 << e) * (16 + f) * 4;
}

static int OV2710_GainUpdate(ISP_PORT IspPort, vsi_u32_t *pAgain, vsi_u32_t *pDgain)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    switch(pOV2710Dev->snsModeId) {
        case OV2710_1080P25_LINEAR_MODE: {
            *pDgain = 1024;   /* no digital gain on OV2710 */
            uint8_t gain_h = 0, gain_l = 0;
            OV2710_CalcGain(pAgain, &gain_h, &gain_l);
            pOV2710Dev->snsRegsInfo.snsData[REG_GAIN_H].data = gain_h;
            pOV2710Dev->snsRegsInfo.snsData[REG_GAIN_L].data = gain_l;
            break;
        }
        default:
            break;
    }

    return BK_OK;
}

static int OV2710_GetSnsRegInfo(ISP_PORT IspPort, ISP_SNS_REGS_INFO_S *pSnsRegsInfo)
{
    OV2710_DEVICE_S *pOV2710Dev = OV2710_GetSensorDev(IspPort);
    if (pOV2710Dev == NULL)
    {
        LOGE("%s %d failed\n", __func__, __LINE__);
        return BK_FAIL;
    }

    os_memcpy(pSnsRegsInfo, &pOV2710Dev->snsRegsInfo, sizeof(*pSnsRegsInfo));

    return BK_OK;
}

static int OV2710_InitIspSnsFunc(ISP_SNS_FUNC_S *pIspSnsFunc)
{
    pIspSnsFunc->pfnSensorInit    = OV2710_Init;
    pIspSnsFunc->pfnSensorExit    = OV2710_Exit;
    pIspSnsFunc->pfnWriteReg      = OV2710_WriteReg;
    pIspSnsFunc->pfnReadReg       = OV2710_ReadReg;
    pIspSnsFunc->pfnSetMode       = OV2710_SetMode;
    pIspSnsFunc->pfnSetStream     = OV2710_SetStream;
    pIspSnsFunc->pfnSetIspDefault = OV2710_SetIspDefault;

    return BK_OK;
}

static int OV2710_InitAeSnsFunc(AE_SNS_FUNC_S *pAeSnsFunc)
{
    pAeSnsFunc->pfnGetAeDefault  = OV2710_GetAeDefault;
    /* Same as csi_f58: VSI AE writes exposure via IntTimeUpdate only.
     * Registering SetFps/SlowFrameRate lets it stretch VTS. */
    pAeSnsFunc->pfnSetFps        = NULL;
    pAeSnsFunc->pfnSlowFrameRate = NULL;
    pAeSnsFunc->pfnIntTimeUpdate = OV2710_IntTimeUpdate;
    pAeSnsFunc->pfnGainUpdate    = OV2710_GainUpdate;
    pAeSnsFunc->pfnSetExpRatio   = NULL;
    pAeSnsFunc->pfnGetSnsRegInfo = OV2710_GetSnsRegInfo;

    return BK_OK;
}

const ISP_SNS_OBJ_S snsOV2710Obj = {
    .pfnInitIspSnsFunc = OV2710_InitIspSnsFunc,
    .pfnInitAeSnsFunc  = OV2710_InitAeSnsFunc,
};

#endif
//#####################################################################################################

avdk_err_t ov2710_detect(bk_camera_sensor_handle_t *handle, bk_camera_sensor_config_t *config);

/*
 * MCLK:24MHz 1920x1080 25fps, MIPI 1-lane, RAW10 (BGGR).
 * Register sequence from the ESP32-P4 reference esp_cam_sensor OV2710 driver
 * (ov2710_mipi_1lane_24Minput_1920x1080_raw10_25fps), delays folded in via
 * the OV2710_REG_DELAY sentinel (value = milliseconds).
 */
static const uint16_t sensor_ov2710_init_table[][2] = {
    {0x3008, 0x82}, // reset
    {OV2710_REG_DELAY, 0x04},
    {0x4800, 0x01}, // Ensure streaming off to make `clock lane` go into LP-11 state.
    {0x3008, 0x42}, // sleep en
    {OV2710_REG_DELAY, 0x04},
    {0x4201, 0x00},
    {0x4202, 0x0f},
    {0x3103, 0x93}, // PLL Clock select
    {0x3017, 0x7f},
    {0x3018, 0xfc},
    {0x3706, 0x61},
    {0x3712, 0x0c},
    {0x3630, 0x6d},
    {0x3800, 0x01}, // HREF Horizontal start point
    {0x3801, 0xb4},
    {0x3802, 0x00},
    {0x3803, 0x0a},
    {0x3818, 0x80},
    {0x3804, 0x07},
    {0x3805, 0x80},
    {0x3806, 0x04},
    {0x3807, 0x38},
    {0x3808, 0x07},
    {0x3809, 0x80},
    {0x380a, 0x04},
    {0x380b, 0x38},
    {0x3810, 0x10},
    {0x3811, 0x06},
    {0x3812, 0x00},
    /* Keep ESP 0x00. VOFFSET+1 made CSI frame height miss 1080 → dead-arm. */
    {0x3813, 0x00},
    {0x3621, 0x04},
    {0x3604, 0x60},
    {0x3603, 0xa7},
    {0x3631, 0x26},
    {0x3600, 0x04},
    {0x3620, 0x37},
    {0x3623, 0x00},
    {0x3702, 0x9e},
    {0x3703, 0x5c},
    {0x3704, 0x40},
    {0x370d, 0x0f},
    {0x3713, 0x9f},
    {0x3714, 0x4c},
    {0x3710, 0x9e},
    {0x3801, 0xc4},
    {0x3605, 0x05},
    {0x3606, 0x3f},
    {0x302d, 0x90},
    {0x370b, 0x40},
    {0x3716, 0x31},
    {0x3707, 0x52},
    {0x380d, 0x74},
    {0x5181, 0x20},
    {0x518f, 0x00},
    {0x4301, 0xff},
    {0x4303, 0x00},
    /* PLL/timing from ESP ov2710_mipi_1lane_24Minput_1920x1080_raw10_25fps
     * (esp-video-components). Sequential 0x300f/0x3011 writes are required;
     * the last 0x300f=0xc3 is RAW10 SELD5=/5. Do not stop at 0x8a. */
    {0x3a00, 0x78},
    {0x300f, 0x88},
    {0x3011, 0x28},
    {0x3a1a, 0x06},
    {0x3a18, 0x00},
    {0x3a19, 0x7a},
    {0x3a13, 0x54},
    {0x382e, 0x0f},
    {0x381a, 0x1a},
    {0x401d, 0x02},// always update blc
    {0x5688, 0x03},
    {0x5684, 0x07},// avg vertical set
    {0x5685, 0xa0},
    {0x5686, 0x04},
    {0x5687, 0x43},
    {0x3011, 0x0a},
    {0x300f, 0x8a},
    {0x3017, 0x00},
    {0x3018, 0x00},
    {0x300e, 0x04},
    {0x4801, 0x0f},
    {0x300f, 0xc3},
    {0x3a0f, 0x40}, // AEC control, AE target
    {0x3a10, 0x38},
    {0x3a1b, 0x48},
    {0x3a1e, 0x30},
    {0x3a11, 0x90},
    {0x3a1f, 0x10},
    {0x380c, 0x09},/*HTS H*/
    {0x380d, 0x74},/*HTS L*/
    {0x380e, 0x05},/*VTS H*/
    {0x380f, 0x2a},/*VTS L*/
    {0x4800, 0x24},
    /* Beken VSI ISP owns AE. ESP leaves sensor AEC on (0x3a00=0x78). */
    {0x3503, 0x03},
    {0x3a00, 0x00},
    {OV2710_REG_DELAY, 0x02},
    {OV2710_REG_END, 0x00},
};

static avdk_err_t ov2710_write_table(bk_camera_bus_t *bus, const uint16_t (*table)[2])
{
    for (int i = 0; ; i++)
    {
        uint16_t reg = table[i][0];
        uint8_t  val = (uint8_t)table[i][1];

        if (reg == OV2710_REG_END)
        {
            break;
        }
        if (reg == OV2710_REG_DELAY)
        {
            rtos_delay_milliseconds(val ? val : 1);
            continue;
        }
        AVDK_RETURN_ON_ERROR(bus->write16(bus, reg, val), TAG, "write reg 0x%04x fail", reg);
    }
    return AVDK_ERR_OK;
}

static uint8_t ov2710_rd8(bk_camera_bus_t *bus, uint16_t reg)
{
    uint8_t v = 0;
    (void)bus->read16(bus, reg, &v);
    return v;
}

static void ov2710_dump_timing(bk_camera_bus_t *bus, const char *where)
{
    uint32_t vts = ((uint32_t)ov2710_rd8(bus, 0x380e) << 8) | ov2710_rd8(bus, 0x380f);
    uint32_t hts = ((uint32_t)ov2710_rd8(bus, 0x380c) << 8) | ov2710_rd8(bus, 0x380d);
    uint8_t e0 = ov2710_rd8(bus, 0x3500);
    uint8_t e1 = ov2710_rd8(bus, 0x3501);
    uint8_t e2 = ov2710_rd8(bus, 0x3502);
    uint32_t exp_lines = ((uint32_t)(e0 & 0x0F) << 12) | ((uint32_t)e1 << 4) | (e2 >> 4);

    LOGI("timing %s: VTS=%u (want %u) HTS=%u exp_lines=%u 3503=0x%02x 3a00=0x%02x\r\n",
         where, (unsigned)vts, (unsigned)OV2710_VTS, (unsigned)hts,
         (unsigned)exp_lines, ov2710_rd8(bus, 0x3503), ov2710_rd8(bus, 0x3a00));
    LOGI("  PLL 3011=0x%02x 3010=0x%02x 300f=0x%02x 300e=0x%02x\r\n",
         ov2710_rd8(bus, 0x3011), ov2710_rd8(bus, 0x3010),
         ov2710_rd8(bus, 0x300f), ov2710_rd8(bus, 0x300e));
}

static avdk_err_t ov2710_init(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    bk_mipi_csi_ext_set_enable(0);

    avdk_err_t ret = ov2710_write_table(bus, sensor_ov2710_init_table);
    if (ret != AVDK_ERR_OK)
    {
        LOGE("%s: init table write failed\n", __func__);
        return ret;
    }
    ov2710_dump_timing(bus, "init");

    bk_mipi_csi_phy_term_set(0x303, 0x808);

    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_set_ppi(bk_camera_sensor_ctlr_t *controller, uint16_t width, uint16_t height)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");

    if (width != WIN_MAX_X || height != WIN_MAX_Y)
    {
        LOGE("%s, %d width: %d, height: %d, fail... (1080p only for now)\n", __func__, __LINE__, width, height);
        return AVDK_ERR_INVAL;
    }

    /* RAW10 CSI-2 data type; window/timing already in the init table.
     * OV2710 on this board uses 1 data lane. */
    bk_mipi_csi_controller_init(width, height, 0x2b, 1);
    ov2710_csi_set_lane_num(1);

    csi_sensor->data.width = width;
    csi_sensor->data.height = height;

    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_set_fps(bk_camera_sensor_ctlr_t *controller, uint16_t fps)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    if (fps > OV2710_FPS || fps < 10)
    {
        LOGE("not supported fps %d (10..%d)\r\n", fps, OV2710_FPS);
        return AVDK_ERR_INVAL;
    }

    if (fps == OV2710_FPS) {
        return AVDK_ERR_OK;
    }

    uint16_t vts = OV2710_PCLK / OV2710_HTS / fps;
    bus->write16(bus, OV2710_REG_VTS_H, UINT16_HB(vts));
    bus->write16(bus, OV2710_REG_VTS_L, UINT16_LB(vts));

    csi_sensor->data.fps = fps;
    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_stream_on(bk_camera_bus_t *bus)
{
    /* 0x4201/0x4202: MIPI frame-sync padding, mirrors the ESP set_stream(1).
     * No delay: EnablePort must follow immediately so CSI does not lock
     * mid-frame (0x0C size errors / green-purple NV12). */
    bus->write16(bus, 0x4201, 0x00);
    bus->write16(bus, 0x4202, 0x00);
    bus->write16(bus, OV2710_REG_STREAM, 0x02);
    ov2710_dump_timing(bus, "stream_on");
    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_set_format(bk_camera_sensor_ctlr_t *controller, bk_camera_sensor_format_t *format)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    AVDK_RETURN_ON_FALSE(format, AVDK_ERR_INVAL, TAG, "format is NULL");
    ov2710_set_ppi(controller, format->width, format->height);
    ov2710_set_fps(controller, format->fps);
    /* Match csi_gc2053: CSI reset while the sensor stays in LP-11. Stream
     * starts after port_init (VSI SetMode / AE) and immediately before
     * EnablePort. Streaming here leaves ~80ms of HS before EnablePort and
     * CSI locks mid-frame (0x0C / green-purple NV12). */
    bk_mipi_csi_controller_reset();
    ov2710_csi_set_lane_num(1);
    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_ctrl(bk_camera_sensor_ctlr_t *controller, uint8_t cmd, uint16_t addr, uint8_t val)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    if (cmd == 0) // sensor reg read
    {
        uint8_t dump_val;
        bus->read16(bus, addr, &dump_val);
        LOGI("ov2710 {%04x, %02x}\n", addr, dump_val);
    }

    if (cmd == 1) // sensor reg write
    {
        uint8_t dump_val;
        bus->read16(bus, addr, &dump_val);
        LOGI("ov2710 {%04x, %02x} -> {%04x, %02x}\n", addr, dump_val, addr, val);
        bus->write16(bus, addr, val);
    }

    if (cmd == 2) // standby, stream stop
    {
        bus->write16(bus, OV2710_REG_STREAM, 0x42);
    }

    if (cmd == 3) // resume from standby, stream start
    {
        ov2710_stream_on(bus);
    }

    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_apply_mirror_flip(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");
    bk_camera_bus_t *bus = csi_sensor->config.bus;

    /* NOTE: mirror/flip also flips Bayer phase. ISP stays BGGR10.
     * Do not tweak 0x3813: VOFFSET+1 breaks CSI 1080p. */
    uint8_t v = 0x80; /* 0x3818 reset value per init table */
    if (csi_sensor->data.hmirror)
    {
        v |= OV2710_MIRROR_BIT;
    }
    if (csi_sensor->data.vflip)
    {
        v |= OV2710_VFLIP_BIT;
    }
    bus->write16(bus, OV2710_REG_MIRROR_FLIP, v);
    return AVDK_ERR_OK;
}

static avdk_err_t ov2710_set_hmirror(bk_camera_sensor_ctlr_t *controller, bool enable)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");

    csi_sensor->data.hmirror = enable;
    return ov2710_apply_mirror_flip(controller);
}

static avdk_err_t ov2710_set_vflip(bk_camera_sensor_ctlr_t *controller, bool enable)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_INVAL, TAG, "csi sensor is NULL");

    csi_sensor->data.vflip = enable;
    return ov2710_apply_mirror_flip(controller);
}

static const csi_sensor_config_t csi_sensor_ov2710 =
{
    .name = "ov2710",
    .clk = MCLK_24M,
    .mipi_data_type = 0x2b,
    .default_width = WIN_MAX_X,
    .default_height = WIN_MAX_Y,
    .default_fps = OV2710_FPS,
    .id = ID_UNKNOW,
    .address = (OV2710_WRITE_ADDRESS >> 1),
    .init = ov2710_init,
    .detect = ov2710_detect,
    .set_ppi = ov2710_set_ppi,
    .set_fps = ov2710_set_fps,
    .reg_ctrl = ov2710_ctrl,
};

static const ISP_PUB_ATTR_S ov2710_mipi_linear_attr = {
    .pSnsObj      = (void*)&snsOV2710Obj,
    .ispInputType = INPUT_TYPE_SENSOR,
    .ispMode      = ISP_MODE_RAW,
    .hdrMode      = HDR_MODE_LINEAR,
    .pixelFormat  = PIXEL_FORMAT_BGGR10,
    .snsFps       = OV2710_FPS * ISP_SNS_FPS_ACCU,
};

static const bk_camera_sensor_format_t ov2710_format_array[] = {
    {
        .width = WIN_MAX_X,
        .height = WIN_MAX_Y,
        .fps = OV2710_FPS,
        .xclk = 24000000,
        .output_pixel_fmt = BK_PIXEL_FORMAT_BGGR10,
    },
};

static avdk_err_t ov2710_query_support_formats(bk_camera_sensor_ctlr_t *controller, bk_camera_sensor_format_array_t *format_array)
{
    AVDK_RETURN_ON_FALSE(format_array, AVDK_ERR_INVAL, TAG, "format array is NULL");
    format_array->format_array = &ov2710_format_array[0];
    format_array->size = ARRAY_SIZE(ov2710_format_array);
    return AVDK_ERR_OK;
}

static void *ov2710_get_sensor_object(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, NULL, TAG, "csi sensor is NULL");
    return (void*)&snsOV2710Obj;
}

static void *ov2710_get_sensor_cfg(bk_camera_sensor_ctlr_t *controller)
{
    bk_camera_csi_sensor_t *csi_sensor = __containerof(controller, bk_camera_csi_sensor_t, ops);
    AVDK_RETURN_ON_FALSE(csi_sensor, NULL, TAG, "csi sensor is NULL");
    return (void*)csi_sensor->sensor_config;
}

avdk_err_t ov2710_detect(bk_camera_sensor_handle_t *handle, bk_camera_sensor_config_t *config)
{
    uint8_t hb_id = 0, lb_id = 0;

    AVDK_RETURN_ON_FALSE(config && config->bus, AVDK_ERR_GENERIC, TAG, "bus is NULL");

    LOGI("%s, rest_pin: %d, pwdn_pin: %d\n", __func__, config->pin_reset, config->pin_pwdn);

    /* 3.95" V1.0 board: GPIO49 = CAM_PWDN, LOW = camera on ("0为开，1为关").
     * NOTE: opposite polarity of the hemi V1.4 official project. */
    if (config->pin_pwdn != 0xFF)
    {
        BK_LOG_ON_ERR(bk_gpio_enable_output(config->pin_pwdn));
        bk_gpio_set_capacity(config->pin_pwdn, GPIO_DRIVER_CAPACITY_3);
        bk_gpio_set_output_low(config->pin_pwdn);
        rtos_delay_milliseconds(5);
    }

    /* GPIO31 = CSI_RST, active low */
    if (config->pin_reset != 0xFF)
    {
        BK_LOG_ON_ERR(bk_gpio_enable_output(config->pin_reset));
        bk_gpio_set_capacity(config->pin_reset, GPIO_DRIVER_CAPACITY_3);
        bk_gpio_set_output_low(config->pin_reset);
        rtos_delay_milliseconds(5);
        bk_gpio_set_output_high(config->pin_reset);
        rtos_delay_milliseconds(20);
    }

    config->bus->write_address = OV2710_WRITE_ADDRESS;
    for (int retry = 0; retry < 3; retry++)
    {
        config->bus->read16(config->bus, CHIP_ID_ADDR_HB, &hb_id);
        config->bus->read16(config->bus, CHIP_ID_ADDR_LB, &lb_id);
        if (hb_id == CHIP_ID_VAL_HB && lb_id == CHIP_ID_VAL_LB) {
            break;
        }
        rtos_delay_milliseconds(5);
    }

    if (hb_id != CHIP_ID_VAL_HB || lb_id != CHIP_ID_VAL_LB)
    {
        LOGW("%s id mismatch: 0x%02X%02X (expect 0x%02X%02X)\n",
             __func__, hb_id, lb_id, CHIP_ID_VAL_HB, CHIP_ID_VAL_LB);
        if (config->pin_reset != 0xFF)
        {
            bk_gpio_set_output_low(config->pin_reset);
        }
        if (config->pin_pwdn != 0xFF)
        {
            bk_gpio_set_output_high(config->pin_pwdn);  /* high = off on V1.0 */
        }
        return AVDK_ERR_GENERIC;
    }

    LOGI("%s success id: 0x%02X%02X\n", __func__, hb_id, lb_id);

    bk_camera_csi_sensor_t *csi_sensor = os_malloc(sizeof(bk_camera_csi_sensor_t));
    AVDK_RETURN_ON_FALSE(csi_sensor, AVDK_ERR_NOMEM, TAG, AVDK_ERR_NOMEM_TEXT);
    os_memset(csi_sensor, 0, sizeof(bk_camera_csi_sensor_t));
    config->bus->write_address = OV2710_WRITE_ADDRESS;
    os_memcpy(&csi_sensor->config, config, sizeof(bk_camera_sensor_config_t));

    csi_sensor->ops.init = ov2710_init;
    csi_sensor->ops.set_format = ov2710_set_format;
    csi_sensor->ops.reg_ctrl = ov2710_ctrl;
    csi_sensor->ops.set_hmirror = ov2710_set_hmirror;
    csi_sensor->ops.set_vflip = ov2710_set_vflip;
    csi_sensor->ops.get_sensor_object = ov2710_get_sensor_object;
    csi_sensor->ops.get_sensor_cfg = ov2710_get_sensor_cfg;
    csi_sensor->ops.query_support_formats = ov2710_query_support_formats;

    csi_sensor->isp_pub_attr = &ov2710_mipi_linear_attr;
    csi_sensor->sensor_config = &csi_sensor_ov2710;
    *handle = (bk_camera_sensor_handle_t)&csi_sensor->ops;

    return AVDK_ERR_OK;
}

BK_CAMERA_SENSOR_DETECT_SECTION(ov2710_detect, CSI_CAMERA_PORT);
