#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ff.h"
#include "sleep.h"
#include "xaxivdma.h"
#include "xaxivdma_hw.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xil_types.h"
#include "xuartps.h"
#include "xparameters.h"
#include "xstatus.h"
#include "emio_sccb_cfg/emio_sccb_cfg.h"
#include "ov5640/ov5640_init.h"
#include "vdma_api/vdma_api.h"

#define VDMA_ID                 XPAR_AXIVDMA_0_DEVICE_ID
#define CAMERA_WIDTH            1024U
#define CAMERA_HEIGHT           768U
#define BYTES_PER_PIXEL         3U
#define IMAGE_STRIDE            (CAMERA_WIDTH * BYTES_PER_PIXEL)
#define IMAGE_BYTES             (IMAGE_STRIDE * CAMERA_HEIGHT)
#define VDMA_BUFFER_BASE        ((UINTPTR)0x08000000U)
#define CAPTURE_WAIT_MS         10000U
#define VDMA_FRAME_STORE_COUNT  XPAR_AXIVDMA_0_NUM_FSTORES
#define BMP_HEADER_BYTES        54U
#define DIAG_FILE_PATH          "0:/diag.txt"
#define IMAGE_FILE_PATH         "0:/capture.bmp"

static XAxiVdma Vdma;
static XUartPs UartConsole;
static FATFS SdFs;
static u8 SdMounted;
static u8 DiagFileReady;

static const char *fatfs_result_name(FRESULT result)
{
    switch (result) {
    case FR_OK: return "FR_OK";
    case FR_DISK_ERR: return "FR_DISK_ERR";
    case FR_INT_ERR: return "FR_INT_ERR";
    case FR_NOT_READY: return "FR_NOT_READY";
    case FR_NO_FILE: return "FR_NO_FILE";
    case FR_NO_PATH: return "FR_NO_PATH";
    case FR_INVALID_NAME: return "FR_INVALID_NAME";
    case FR_DENIED: return "FR_DENIED";
    case FR_EXIST: return "FR_EXIST";
    case FR_INVALID_OBJECT: return "FR_INVALID_OBJECT";
    case FR_WRITE_PROTECTED: return "FR_WRITE_PROTECTED";
    case FR_INVALID_DRIVE: return "FR_INVALID_DRIVE";
    case FR_NOT_ENABLED: return "FR_NOT_ENABLED";
    case FR_NO_FILESYSTEM: return "FR_NO_FILESYSTEM";
    case FR_MKFS_ABORTED: return "FR_MKFS_ABORTED";
    case FR_TIMEOUT: return "FR_TIMEOUT";
    case FR_LOCKED: return "FR_LOCKED";
    case FR_NOT_ENOUGH_CORE: return "FR_NOT_ENOUGH_CORE";
    case FR_TOO_MANY_OPEN_FILES: return "FR_TOO_MANY_OPEN_FILES";
    case FR_INVALID_PARAMETER: return "FR_INVALID_PARAMETER";
    default: return "FR_UNKNOWN";
    }
}

static const char *fatfs_result_hint(FRESULT result)
{
    switch (result) {
    case FR_DISK_ERR: return "low-level SD read/write error; check card and SD interface";
    case FR_NOT_READY: return "card absent or not initialized; check insertion and power";
    case FR_NO_FILESYSTEM: return "no valid FAT filesystem; use a FAT32 volume";
    case FR_NO_PATH: return "directory path does not exist";
    case FR_INVALID_DRIVE: return "logical drive is invalid; expected drive 0:/";
    case FR_INVALID_NAME: return "file path/name is invalid";
    case FR_WRITE_PROTECTED: return "card is write-protected";
    case FR_DENIED: return "write denied or volume/directory is full";
    case FR_NOT_ENABLED: return "FatFs volume is not registered";
    default: return "see FatFs result code";
    }
}

static void diag_append_to_sd(const char *line)
{
    FIL file;
    FRESULT result;
    UINT written = 0U;
    u8 record[196];
    size_t length;

    if ((!SdMounted) || (!DiagFileReady)) {
        return;
    }

    length = strlen(line);
    if ((length + 2U) > sizeof(record)) {
        length = sizeof(record) - 2U;
    }
    memcpy(record, line, length);
    record[length++] = '\r';
    record[length++] = '\n';

    result = f_open(&file, DIAG_FILE_PATH, FA_OPEN_APPEND | FA_WRITE);
    if (result != FR_OK) {
        xil_printf("[E-LOG-001] f_open(%s)=%s(%d)\r\n",
                   DIAG_FILE_PATH, fatfs_result_name(result), (int)result);
        DiagFileReady = 0U;
        return;
    }

    result = f_write(&file, record, (UINT)length, &written);
    if ((result != FR_OK) || (written != (UINT)length)) {
        xil_printf("[E-LOG-002] f_write(%s)=%s(%d), written=%u/%u\r\n",
                   DIAG_FILE_PATH, fatfs_result_name(result), (int)result,
                   (unsigned int)written, (unsigned int)length);
        DiagFileReady = 0U;
    } else if (f_sync(&file) != FR_OK) {
        xil_printf("[E-LOG-003] f_sync(%s) failed\r\n", DIAG_FILE_PATH);
        DiagFileReady = 0U;
    }

    if (f_close(&file) != FR_OK) {
        xil_printf("[E-LOG-004] f_close(%s) failed\r\n", DIAG_FILE_PATH);
        DiagFileReady = 0U;
    }
}

static void diagf(const char *format, ...)
{
    char line[192];
    va_list args;

    va_start(args, format);
    (void)vsnprintf(line, sizeof(line), format, args);
    va_end(args);

    xil_printf("%s\r\n", line);
    diag_append_to_sd(line);
}

static void report_fatfs_error(const char *code, const char *operation,
                               FRESULT result)
{
    diagf("[%s] %s -> %s(%d): %s", code, operation,
          fatfs_result_name(result), (int)result, fatfs_result_hint(result));
}

static void start_sd_diagnostics(void)
{
    FIL file;
    FRESULT result;
    UINT written = 0U;
    static const char header[] = "camera_test diagnostic log\r\n";

    result = f_mount(&SdFs, "0:/", 1U);
    if (result != FR_OK) {
        SdMounted = 0U;
        report_fatfs_error("E-SD-001", "f_mount(\"0:/\")", result);
        return;
    }
    SdMounted = 1U;

    result = f_open(&file, DIAG_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (result != FR_OK) {
        DiagFileReady = 0U;
        report_fatfs_error("E-SD-002", "f_open(\"0:/diag.txt\")", result);
        return;
    }
    DiagFileReady = 1U;

    result = f_write(&file, header, (UINT)(sizeof(header) - 1U), &written);
    if ((result != FR_OK) || (written != (UINT)(sizeof(header) - 1U))) {
        DiagFileReady = 0U;
        xil_printf("[E-SD-003] create diagnostic log: %s(%d), written=%u/%u\r\n",
                   fatfs_result_name(result), (int)result,
                   (unsigned int)written, (unsigned int)(sizeof(header) - 1U));
    }
    if (f_sync(&file) != FR_OK) {
        DiagFileReady = 0U;
        xil_printf("[E-SD-004] sync diagnostic log failed\r\n");
    }
    if (f_close(&file) != FR_OK) {
        DiagFileReady = 0U;
        xil_printf("[E-SD-005] close diagnostic log failed\r\n");
    }

    if (DiagFileReady) {
        diagf("[SD] mounted 0:/; diagnostic log=%s", DIAG_FILE_PATH);
    }
}

static void put_le16(u8 *dst, u16 value)
{
    dst[0] = (u8)(value & 0xFFU);
    dst[1] = (u8)((value >> 8) & 0xFFU);
}

static void put_le32(u8 *dst, u32 value)
{
    dst[0] = (u8)(value & 0xFFU);
    dst[1] = (u8)((value >> 8) & 0xFFU);
    dst[2] = (u8)((value >> 16) & 0xFFU);
    dst[3] = (u8)((value >> 24) & 0xFFU);
}

static void make_bmp_header(u8 header[BMP_HEADER_BYTES])
{
    memset(header, 0, BMP_HEADER_BYTES);
    header[0] = 'B';
    header[1] = 'M';
    put_le32(&header[2], BMP_HEADER_BYTES + IMAGE_BYTES);
    put_le32(&header[10], BMP_HEADER_BYTES);
    put_le32(&header[14], 40U);
    put_le32(&header[18], CAMERA_WIDTH);
    put_le32(&header[22], (u32)(-(s32)CAMERA_HEIGHT));
    put_le16(&header[26], 1U);
    put_le16(&header[28], 24U);
    put_le32(&header[30], 0U);
    put_le32(&header[34], IMAGE_BYTES);
}

static void dump_vdma_write_registers(const char *reason)
{
    u32 base = XPAR_AXIVDMA_0_BASEADDR;
    u32 sr;
    u32 ctrl = XAxiVdma_ReadReg(base, XAXIVDMA_RX_OFFSET + XAXIVDMA_CR_OFFSET);
    u32 vsize = XAxiVdma_ReadReg(base, XAXIVDMA_S2MM_ADDR_OFFSET + XAXIVDMA_VSIZE_OFFSET);
    u32 hsize = XAxiVdma_ReadReg(base, XAXIVDMA_S2MM_ADDR_OFFSET + XAXIVDMA_HSIZE_OFFSET);
    u32 stride = XAxiVdma_ReadReg(base, XAXIVDMA_S2MM_ADDR_OFFSET + XAXIVDMA_STRD_FRMDLY_OFFSET);
    u32 start_addr = XAxiVdma_ReadReg(base, XAXIVDMA_S2MM_ADDR_OFFSET + XAXIVDMA_START_ADDR_OFFSET);

    sr = XAxiVdma_ReadReg(base, XAXIVDMA_RX_OFFSET + XAXIVDMA_SR_OFFSET);

    diagf("[VDMA-REG] %s: base=0x%08lx S2MM_CR=0x%08lx S2MM_SR=0x%08lx",
          reason, (unsigned long)base, (unsigned long)ctrl, (unsigned long)sr);
    diagf("[VDMA-REG] S2MM_VSIZE=%lu HSIZE=%lu STRIDE=%lu START_ADDR=0x%08lx",
          (unsigned long)vsize, (unsigned long)hsize,
          (unsigned long)stride, (unsigned long)start_addr);
    diagf("[VDMA-ERR] internal=%u slave=%u decode=%u frame_size_less=%u line_size_less=%u frame_size_more=%u",
          (sr & XAXIVDMA_SR_ERR_INTERNAL_MASK) != 0U,
          (sr & XAXIVDMA_SR_ERR_SLAVE_MASK) != 0U,
          (sr & XAXIVDMA_SR_ERR_DECODE_MASK) != 0U,
          (sr & XAXIVDMA_SR_ERR_FSZ_LESS_MASK) != 0U,
          (sr & XAXIVDMA_SR_ERR_LSZ_LESS_MASK) != 0U,
          (sr & XAXIVDMA_SR_ERR_FSZ_MORE_MASK) != 0U);
}

static int wait_for_one_frame(u32 *last_pending)
{
    u32 elapsed_ms;
    u32 size_error_count = 0U;

    *last_pending = 0U;
    for (elapsed_ms = 0U; elapsed_ms < CAPTURE_WAIT_MS; ++elapsed_ms) {
        u32 pending = XAxiVdma_IntrGetPending(&Vdma, XAXIVDMA_WRITE);
        *last_pending = pending;

        if ((pending & XAXIVDMA_IXR_ERROR_MASK) != 0U) {
            u32 sr = XAxiVdma_ReadReg(XPAR_AXIVDMA_0_BASEADDR,
                                      XAXIVDMA_RX_OFFSET + XAXIVDMA_SR_OFFSET);
            u32 size_error_mask = XAXIVDMA_SR_ERR_FSZ_LESS_MASK |
                                  XAXIVDMA_SR_ERR_LSZ_LESS_MASK |
                                  XAXIVDMA_SR_ERR_FSZ_MORE_MASK;
            u32 fatal_mask = XAXIVDMA_SR_ERR_SLAVE_MASK |
                             XAXIVDMA_SR_ERR_DECODE_MASK;

            XAxiVdma_IntrClear(&Vdma, XAXIVDMA_IXR_ERROR_MASK,
                               XAXIVDMA_WRITE);
            if (((sr & fatal_mask) != 0U) ||
                (((sr & XAXIVDMA_SR_ERR_INTERNAL_MASK) != 0U) &&
                 ((sr & size_error_mask) == 0U))) {
                return XST_FAILURE;
            }

            ++size_error_count;
            diagf("[VDMA-WARN] recoverable startup line/frame-size mismatch %u; SR=0x%08lx; waiting for a clean frame",
                  (unsigned int)size_error_count, (unsigned long)sr);
            if (size_error_count > 1U) {
                return XST_FAILURE;
            }
        }

        if ((pending & XAXIVDMA_IXR_FRMCNT_MASK) != 0U) {
            XAxiVdma_IntrClear(&Vdma, XAXIVDMA_IXR_FRMCNT_MASK,
                               XAXIVDMA_WRITE);
            return XST_SUCCESS;
        }

        usleep(1000U);
    }

    return XST_FAILURE;
}

static int stop_capture(void)
{
    u32 timeout_ms;

    XAxiVdma_DmaStop(&Vdma, XAXIVDMA_WRITE);
    XAxiVdma_DmaStop(&Vdma, XAXIVDMA_READ);
    for (timeout_ms = 0U; timeout_ms < CAPTURE_WAIT_MS; ++timeout_ms) {
        if (!XAxiVdma_IsBusy(&Vdma, XAXIVDMA_WRITE) &&
            !XAxiVdma_IsBusy(&Vdma, XAXIVDMA_READ)) {
            return XST_SUCCESS;
        }
        usleep(1000U);
    }

    return XST_FAILURE;
}

static int save_bmp_to_sd(void)
{
    FIL image_file;
    FRESULT result;
    FRESULT failure_result = FR_OK;
    UINT written = 0U;
    u8 header[BMP_HEADER_BYTES];
    const char *failure_stage = NULL;
    UINT expected_bytes = 0U;
    u32 error_code = 0U;

    if (!SdMounted) {
        result = f_mount(&SdFs, "0:/", 1U);
        if (result != FR_OK) {
            report_fatfs_error("E-SD-001", "f_mount(\"0:/\") before image save", result);
            return XST_FAILURE;
        }
        SdMounted = 1U;
    }

    diagf("[SD] creating %s, expected size=%lu bytes", IMAGE_FILE_PATH,
          (unsigned long)(BMP_HEADER_BYTES + IMAGE_BYTES));
    result = f_open(&image_file, IMAGE_FILE_PATH,
                    FA_CREATE_ALWAYS | FA_WRITE);
    if (result != FR_OK) {
        report_fatfs_error("E-SD-010", "f_open(\"0:/capture.bmp\")", result);
        return XST_FAILURE;
    }

    make_bmp_header(header);
    result = f_write(&image_file, header, BMP_HEADER_BYTES, &written);
    if ((result != FR_OK) || (written != BMP_HEADER_BYTES)) {
        error_code = 11U;
        failure_stage = "f_write(BMP header)";
        failure_result = result;
        expected_bytes = BMP_HEADER_BYTES;
        goto close_file;
    }

    written = 0U;
    result = f_write(&image_file, (const void *)VDMA_BUFFER_BASE,
                     IMAGE_BYTES, &written);
    if ((result != FR_OK) || (written != IMAGE_BYTES)) {
        error_code = 12U;
        failure_stage = "f_write(image pixels)";
        failure_result = result;
        expected_bytes = IMAGE_BYTES;
        goto close_file;
    }

    result = f_sync(&image_file);
    if (result != FR_OK) {
        error_code = 13U;
        failure_stage = "f_sync(capture.bmp)";
        failure_result = result;
        expected_bytes = BMP_HEADER_BYTES + IMAGE_BYTES;
        goto close_file;
    }

close_file:
    result = f_close(&image_file);
    if (result != FR_OK) {
        diagf("[E-SD-014] f_close(%s) -> %s(%d)", IMAGE_FILE_PATH,
              fatfs_result_name(result), (int)result);
        if (error_code == 0U) {
            error_code = 14U;
            failure_stage = "f_close(capture.bmp)";
            failure_result = result;
            expected_bytes = BMP_HEADER_BYTES + IMAGE_BYTES;
            written = 0U;
        }
    }

    if (error_code != 0U) {
        diagf("[E-SD-%03lu] %s -> %s(%d), bytes=%u/%u; %s",
              (unsigned long)error_code, failure_stage,
              fatfs_result_name(failure_result), (int)failure_result,
              (unsigned int)written, (unsigned int)expected_bytes,
              fatfs_result_hint(failure_result));
        return XST_FAILURE;
    }

    diagf("[OK] saved %s (%lu bytes, 1024x768 BMP)", IMAGE_FILE_PATH,
          (unsigned long)(BMP_HEADER_BYTES + IMAGE_BYTES));
    return XST_SUCCESS;
}

static void stop_after_error(void)
{
    diagf("[HALT] Diagnostic code is above; fix it and relaunch the application.");
    while (1) {
        sleep(1U);
    }
}

static int init_uart_console(void)
{
    XUartPs_Config *config;
    int status;

    config = XUartPs_LookupConfig(XPAR_XUARTPS_0_DEVICE_ID);
    if (config == NULL) {
        return XST_FAILURE;
    }

    status = XUartPs_CfgInitialize(&UartConsole, config, config->BaseAddress);
    if (status != XST_SUCCESS) {
        return status;
    }

    return XUartPs_SetBaudRate(&UartConsole, 115200U);
}

int main(void)
{
    int status;
    u8 camera_status;
    u16 camera_id;
    u32 pending;

    status = init_uart_console();
    if (status != XST_SUCCESS) {
        while (1) {
            sleep(1U);
        }
    }

    diagf("[BOOT] camera_test diagnostic build");
    diagf("[UART] PS UART0 initialized at 115200; xil_printf stdout base=0x%08lx",
          (unsigned long)STDOUT_BASEADDRESS);
    diagf("[INFO] capture=%ux%u, RGB24, stride=%u, frame_bytes=%lu, buffer=0x%08lx",
          CAMERA_WIDTH, CAMERA_HEIGHT, IMAGE_STRIDE,
          (unsigned long)IMAGE_BYTES, (unsigned long)VDMA_BUFFER_BASE);
    start_sd_diagnostics();

    status = emio_init();
    if (status != XST_SUCCESS) {
        diagf("[E-CAM-001] PS GPIO/EMIO init failed: status=%d; GPIO device id=%d",
              status, XPAR_XGPIOPS_0_DEVICE_ID);
        stop_after_error();
    }
    diagf("[CAM] EMIO GPIO initialized: SCCB SCL=EMIO%u SDA=EMIO%u",
          EMIO_SCL_NUM, EMIO_SDA_NUM);

    camera_status = ov5640_init(CAMERA_WIDTH, CAMERA_HEIGHT, 2570U, 980U);
    camera_id = ov5640_last_chip_id();
    diagf("[CAM] SCCB chip ID read=0x%04x, expected=0x5640", camera_id);
    if (camera_status != 0U) {
        if (camera_id != 0x5640U) {
            diagf("[E-CAM-002] OV5640 not detected: ID=0x%04x. Check camera power, ribbon orientation, ground, and SCCB wires on EMIO54/55.",
                  camera_id);
        } else {
            diagf("[E-CAM-003] OV5640 register initialization failed: code=%u", camera_status);
        }
        stop_after_error();
    }
    diagf("[CAM] OV5640 initialized at 1024x768.");

    Xil_DCacheFlushRange((INTPTR)VDMA_BUFFER_BASE,
                         IMAGE_BYTES * VDMA_FRAME_STORE_COUNT);
    diagf("[VDMA] device id=%d base=0x%08lx; S2MM buffer=0x%08lx; frame stores=%u",
          VDMA_ID, (unsigned long)XPAR_AXIVDMA_0_BASEADDR,
          (unsigned long)VDMA_BUFFER_BASE, VDMA_FRAME_STORE_COUNT);

    status = run_vdma_frame_buffer(&Vdma, VDMA_ID, CAMERA_WIDTH, CAMERA_HEIGHT,
                                   (int)VDMA_BUFFER_BASE, 2, 1, BOTH);
    if (status != XST_SUCCESS) {
        diagf("[E-VDMA-001] VDMA configure/start failed: status=%d", status);
        dump_vdma_write_registers("configure/start failure");
        stop_after_error();
    }

    status = XAxiVdma_StartParking(&Vdma, 0U, XAXIVDMA_WRITE);
    if (status != XST_SUCCESS) {
        diagf("[E-VDMA-002] select frame store 0 failed: status=%d", status);
        dump_vdma_write_registers("parking failure");
        stop_after_error();
    }
    diagf("[VDMA] S2MM armed; starting the camera stream now");
    diagf("[VDMA] frame counter is 2 so one partial startup frame can be skipped");
    ov5640_start_stream();
    diagf("[CAM] OV5640 stream enabled");
    diagf("[VDMA] waiting up to %u ms for a clean frame", CAPTURE_WAIT_MS);

    if (wait_for_one_frame(&pending) != XST_SUCCESS) {
        if ((pending & XAXIVDMA_IXR_ERROR_MASK) != 0U) {
            diagf("[E-VDMA-003] S2MM error interrupt: pending=0x%08lx",
                  (unsigned long)pending);
        } else {
            diagf("[E-VDMA-004] no complete frame within %u ms; pending=0x%08lx. Check PCLK/VSYNC/HREF/data input and camera timing.",
                  CAPTURE_WAIT_MS, (unsigned long)pending);
        }
        dump_vdma_write_registers("frame wait failure");
        XAxiVdma_DmaStop(&Vdma, XAXIVDMA_WRITE);
        XAxiVdma_DmaStop(&Vdma, XAXIVDMA_READ);
        stop_after_error();
    }
    diagf("[CAPTURE] one frame received; pending=0x%08lx", (unsigned long)pending);

    if (stop_capture() != XST_SUCCESS) {
        diagf("[E-VDMA-005] S2MM channel did not stop within %u ms", CAPTURE_WAIT_MS);
        dump_vdma_write_registers("stop failure");
        stop_after_error();
    }
    diagf("[VDMA] S2MM stopped; invalidating CPU cache for captured frame");
    Xil_DCacheInvalidateRange((INTPTR)VDMA_BUFFER_BASE, IMAGE_BYTES);

    if (save_bmp_to_sd() != XST_SUCCESS) {
        diagf("[E-SD-099] image save failed; see the preceding FatFs result and hint");
        stop_after_error();
    }

    diagf("[DONE] capture and SD write completed. Remove the card only after stopping/powering down the board.");
    while (1) {
        sleep(1U);
    }
}

