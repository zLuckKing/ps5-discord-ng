#include "stream_avcap.h"
#include "stream_log.h"

#include <opus/opus.h>
#include <ps5/kernel.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "codec_api.h"
#include "codec_app_def.h"
#include "codec_def.h"

extern int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                                    uint32_t flags, const void *opts, int *res);

typedef int (*fn_init_t)(void);
typedef int (*fn_term_t)(void);
typedef int (*fn_get_support_t)(void *info32);
typedef int (*fn_get_vout_mode_t)(uint32_t *mode);
typedef int (*fn_query_mem_t)(const void *q90, uint64_t *size_a, uint64_t *size_b);
typedef int (*fn_alloc_mem_t)(uint64_t size_a, uint64_t size_b, void *out_a, void *out_b);
typedef int (*fn_free_mem_t)(void *a, void *b);
typedef int (*fn_open_video_t)(uint64_t *handle, const void *block, uint32_t flags);
typedef int (*fn_open_audio_t)(uint64_t *handle, const void *params, uint32_t flags);
typedef int (*fn_start_t)(uint64_t handle);
typedef int (*fn_stop_t)(uint64_t handle);
typedef int (*fn_close_t)(uint64_t handle);
typedef int (*fn_get_non_vcl_t)(uint64_t handle, void *out1a8);
typedef int (*fn_get_non_vcl2_t)(const void *req28, void *out1a8);
typedef int (*fn_read_video_t)(uint64_t handle, void *buf, uint64_t cap, void *info70, int flags);
typedef int (*fn_read_audio_t)(uint64_t handle, void *buf, uint64_t cap, void *info10, int flags);
typedef int (*fn_req_keyframe_t)(uint64_t handle);
typedef int (*fn_ra_slot_t)(uint32_t fid, uint32_t *slot, uint32_t *x);
typedef int (*fn_ra_change_state_t)(uint32_t fid, const char *state, uint32_t arg3, uint32_t pid);
typedef int (*fn_ra_set_cb_t)(int id, void (*cb)(int, int, void *), void *ud);
typedef int (*fn_ra_is_exec_t)(int id, const char *state);

#define RA_FID_SCREEN_SHARE  165u
#define RA_FID_REMOTEPLAY_4K 182u
#define AVCAP_H264_PROFILE_IDC 0u

static struct {
    int loaded;
    int is_1360;
    fn_init_t          Initialize;
    fn_term_t          Terminate;
    fn_get_support_t   GetSupportInformation;
    fn_get_vout_mode_t GetVideoOutMode;
    fn_query_mem_t     QueryVideoEncoderMemorySize;
    fn_alloc_mem_t     AllocateVideoEncoderMemory;
    fn_free_mem_t      FreeEncoderVideoMemory;
    fn_open_video_t    OpenVideo;
    fn_open_audio_t    OpenAudio;
    fn_start_t         Start;
    fn_stop_t          Stop;
    fn_close_t         Close;
    fn_get_non_vcl_t   GetNonVclNalUnitStream;
    fn_get_non_vcl2_t  GetNonVclNalUnitStream2;
    fn_read_video_t    ReadVideo;
    fn_read_audio_t    ReadAudio;
    fn_req_keyframe_t  RequestKeyFrame;
    fn_ra_slot_t         ra_slot;
    fn_ra_change_state_t ra_change_state;
    fn_ra_set_cb_t       ra_set_cb;
    fn_ra_is_exec_t      ra_is_exec;
} g_av;

static int        g_ra4k_registered = 0;
static atomic_int g_ra4k_event      = 0;
static atomic_int g_ra4k_want_run   = 0;

static void ra4k_callback(int id, int event, void *info) {
    if (id != (int)RA_FID_REMOTEPLAY_4K || event != 1 || !info) return;
    const uint8_t *res = (const uint8_t *)info;
    uint32_t count = 0;
    memcpy(&count, res + 4, sizeof(count));
    if (count > 5) return;
    const char *want = atomic_load(&g_ra4k_want_run) ? "RUNNING" : "STOP";
    for (uint32_t i = 0; i < count; i++) {
        if (strncmp((const char *)res + 0x18 + i * 0x20, want, 0x20) == 0) {
            atomic_store(&g_ra4k_event, res[0] == 1 ? 1 : -1);
            return;
        }
    }
}

static int ra4k_wait(void) {
    for (unsigned i = 0; i < 3000; i++) {
        int ev = atomic_load(&g_ra4k_event);
        if (ev) return ev > 0 ? 0 : (int)0x81950008;
        usleep(5000);
    }
    return (int)0x81950008;
}

static int ra4k_acquire(void) {
    if (!g_av.ra_set_cb || !g_av.ra_is_exec || !g_av.ra_change_state) {
        slog("[avcap] RA 0xb6 symbols missing\n");
        return -1;
    }
    if (!g_ra4k_registered) {
        int rc = g_av.ra_set_cb((int)RA_FID_REMOTEPLAY_4K, ra4k_callback, NULL);
        slog("[avcap] RA 0xb6 SetCallback -> %#x\n", rc);
        if (rc < 0) return rc;
        g_ra4k_registered = 1;
    }
    int ex = g_av.ra_is_exec((int)RA_FID_REMOTEPLAY_4K, "RUNNING");
    slog("[avcap] RA 0xb6 IsExecutable(RUNNING) -> %d\n", ex);
    if (ex != 1) return ex < 0 ? ex : (int)0x81950008;
    atomic_store(&g_ra4k_want_run, 1);
    atomic_store(&g_ra4k_event, 0);
    int rc = g_av.ra_change_state(RA_FID_REMOTEPLAY_4K, "RUNNING", 0, (uint32_t)getpid());
    slog("[avcap] RA 0xb6 ChangeState(RUNNING) -> %#x\n", rc);
    if (rc < 0) return rc;
    rc = ra4k_wait();
    slog("[avcap] RA 0xb6 RUNNING wait -> %#x\n", rc);
    if (rc < 0) {
        atomic_store(&g_ra4k_want_run, 0);
        atomic_store(&g_ra4k_event, 0);
        if (g_av.ra_change_state(RA_FID_REMOTEPLAY_4K, "STOP", 0, (uint32_t)getpid()) >= 0)
            ra4k_wait();
        return rc;
    }
    return 0;
}

static void ra4k_release(void) {
    if (!g_av.ra_change_state) return;
    atomic_store(&g_ra4k_want_run, 0);
    atomic_store(&g_ra4k_event, 0);
    int rc = g_av.ra_change_state(RA_FID_REMOTEPLAY_4K, "STOP", 0, (uint32_t)getpid());
    if (rc >= 0) rc = ra4k_wait();
    slog("[avcap] RA 0xb6 STOP -> %#x\n", rc);
}struct transcode_ctx {
    ISVCDecoder *dec;
    int dec_inited;
    ISVCEncoder *enc;
    int enc_inited;
    int enc_w, enc_h;
    uint8_t *yuv;
    size_t yuv_cap;
    int logged_active;
    uint64_t frame_count;
    int sps_pps_fed;
};

static void transcode_teardown(struct transcode_ctx *tc) {
    if (!tc) return;
    if (tc->dec) {
        (*tc->dec)->Uninitialize(tc->dec);
        WelsDestroyDecoder(tc->dec);
        tc->dec = NULL;
    }
    if (tc->enc) {
        (*tc->enc)->Uninitialize(tc->enc);
        WelsDestroySVCEncoder(tc->enc);
        tc->enc = NULL;
    }
    free(tc->yuv);
    memset(tc, 0, sizeof(*tc));
}

static int transcode_init_decoder(struct transcode_ctx *tc) {
    if (WelsCreateDecoder(&tc->dec) != 0 || !tc->dec) {
        slog("[avcap] WelsCreateDecoder failed\n");
        return -1;
    }
    SDecodingParam dp;
    memset(&dp, 0, sizeof(dp));
    dp.uiTargetDqLayer = (uint8_t)-1;
    dp.eEcActiveIdc = ERROR_CON_SLICE_COPY;
    dp.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_DEFAULT;
    if ((*tc->dec)->Initialize(tc->dec, &dp) != 0) {
        slog("[avcap] OpenH264 decoder Initialize failed\n");
        WelsDestroyDecoder(tc->dec);
        tc->dec = NULL;
        return -1;
    }
    tc->dec_inited = 1;
    slog("[avcap] OpenH264 decoder ready (Main/CABAC input)\n");
    return 0;
}

static int transcode_init_encoder(struct transcode_ctx *tc, int w, int h) {
    if (tc->enc) {
        (*tc->enc)->Uninitialize(tc->enc);
        WelsDestroySVCEncoder(tc->enc);
        tc->enc = NULL;
    }
    if (WelsCreateSVCEncoder(&tc->enc) != 0 || !tc->enc) {
        slog("[avcap] WelsCreateSVCEncoder failed\n");
        return -1;
    }
    SEncParamExt p;
    memset(&p, 0, sizeof(p));
    (*tc->enc)->GetDefaultParams(tc->enc, &p);
    p.iUsageType             = SCREEN_CONTENT_REAL_TIME;
    p.iPicWidth              = w;
    p.iPicHeight             = h;
    p.fMaxFrameRate          = 30.0f;
    p.iTargetBitrate         = 3500000;
    p.iRCMode                = RC_BITRATE_MODE;
    p.uiIntraPeriod          = 60;
    p.eSpsPpsIdStrategy      = CONSTANT_ID;
    p.iEntropyCodingModeFlag = 0;
    p.iSpatialLayerNum = 1;
    p.iTemporalLayerNum = 1;
    p.sSpatialLayers[0].uiProfileIdc = PRO_BASELINE;
    p.sSpatialLayers[0].iVideoWidth = w;
    p.sSpatialLayers[0].iVideoHeight = h;
    p.sSpatialLayers[0].fFrameRate = 30.0f;
    p.sSpatialLayers[0].iSpatialBitrate = 3500000;
    p.sSpatialLayers[0].iMaxSpatialBitrate = 3500000;
    p.iMultipleThreadIdc     = 4;
    p.bEnableFrameSkip       = true;
    p.iMaxQp                 = 42;
    p.iMinQp                 = 18;
    if ((*tc->enc)->InitializeExt(tc->enc, &p) != 0) {
        slog("[avcap] OpenH264 encoder InitializeExt failed (w=%d h=%d)\n", w, h);
        WelsDestroySVCEncoder(tc->enc);
        tc->enc = NULL;
        return -1;
    }
    tc->enc_inited = 1;
    tc->enc_w = w;
    tc->enc_h = h;
    slog("[avcap] OpenH264 encoder ready: %dx%d Baseline/CAVLC 3.5Mbps 30fps (4 threads)\n", w, h);
    return 0;
}

static int transcode_init(struct transcode_ctx *tc, int w, int h) {
    memset(tc, 0, sizeof(*tc));
    if (transcode_init_decoder(tc) != 0) {
        transcode_teardown(tc);
        return -1;
    }
    if (transcode_init_encoder(tc, w, h) != 0) {
        transcode_teardown(tc);
        return -1;
    }
    tc->yuv_cap = (size_t)w * h * 3 / 2;
    tc->yuv = (uint8_t *)aligned_alloc(64, tc->yuv_cap);
    if (!tc->yuv) {
        transcode_teardown(tc);
        return -1;
    }
    return 0;
}

static int transcode_decode_frame(struct transcode_ctx *tc,
                                  const uint8_t *sps, size_t sps_len,
                                  const uint8_t *pps, size_t pps_len,
                                  const uint8_t *annexb, size_t len) {
    if (!tc->dec) return -1;

    if (!tc->sps_pps_fed && sps_len > 0 && pps_len > 0) {
        static const uint8_t sc[4] = {0, 0, 0, 1};
        uint8_t sps_buf[0x100];
        uint8_t pps_buf[0x100];
        size_t sps_total, pps_total;

        int has_sps_sc = (sps_len >= 3 && sps[0] == 0 && sps[1] == 0 &&
                          (sps[2] == 1 || (sps_len >= 4 && sps[2] == 0 && sps[3] == 1)));
        int has_pps_sc = (pps_len >= 3 && pps[0] == 0 && pps[1] == 0 &&
                          (pps[2] == 1 || (pps_len >= 4 && pps[2] == 0 && pps[3] == 1)));

        if (has_sps_sc) {
            memcpy(sps_buf, sps, sps_len);
            sps_total = sps_len;
        } else {
            memcpy(sps_buf, sc, 4);
            memcpy(sps_buf + 4, sps, sps_len);
            sps_total = 4 + sps_len;
        }
        if (has_pps_sc) {
            memcpy(pps_buf, pps, pps_len);
            pps_total = pps_len;
        } else {
            memcpy(pps_buf, sc, 4);
            memcpy(pps_buf + 4, pps, pps_len);
            pps_total = 4 + pps_len;
        }

        unsigned char *pd[3] = {NULL, NULL, NULL};
        SBufferInfo si;
        memset(&si, 0, sizeof(si));
        (*tc->dec)->DecodeFrameNoDelay(tc->dec, sps_buf, (int)sps_total, pd, &si);
        memset(&si, 0, sizeof(si));
        (*tc->dec)->DecodeFrameNoDelay(tc->dec, pps_buf, (int)pps_total, pd, &si);
        tc->sps_pps_fed = 1;
        slog("[avcap] OpenH264 decoder: fed SPS (%zu B) + PPS (%zu B) before first frame\n",
             sps_len, pps_len);
    }

    unsigned char *pData[3] = {NULL, NULL, NULL};
    SBufferInfo info;
    memset(&info, 0, sizeof(info));
    DECODING_STATE st = (*tc->dec)->DecodeFrameNoDelay(tc->dec,
                            (const unsigned char *)annexb, (int)len, pData, &info);
    if (st != dsErrorFree) return 0;
    if (info.iBufferStatus != 1) return 0;

    int w = info.UsrData.sSystemBuffer.iWidth;
    int h = info.UsrData.sSystemBuffer.iHeight;
    if (w <= 0 || h <= 0) return 0;

    if (!tc->enc_inited || w != tc->enc_w || h != tc->enc_h) {
        slog("[avcap] OpenH264 encoder reinit: %dx%d -> %dx%d\n",
             tc->enc_w, tc->enc_h, w, h);
        if (transcode_init_encoder(tc, w, h) != 0) return -1;
        size_t need = (size_t)w * h * 3 / 2;
        if (need > tc->yuv_cap) {
            uint8_t *n = (uint8_t *)aligned_alloc(64, need);
            if (!n) return -1;
            free(tc->yuv);
            tc->yuv = n;
            tc->yuv_cap = need;
        }
    }

    int ys = info.UsrData.sSystemBuffer.iStride[0];
    int uvs = info.UsrData.sSystemBuffer.iStride[1];
    uint8_t *dy = tc->yuv;
    uint8_t *du = tc->yuv + (size_t)w * h;
    uint8_t *dv = du + (size_t)(w / 2) * (h / 2);
    for (int i = 0; i < h; i++)
        memcpy(dy + i * w, pData[0] + i * ys, w);
    for (int i = 0; i < h / 2; i++) {
        memcpy(du + i * (w / 2), pData[1] + i * uvs, w / 2);
        memcpy(dv + i * (w / 2), pData[2] + i * uvs, w / 2);
    }
    return 1;
}

static int transcode_encode_frame(struct transcode_ctx *tc,
                                  uint8_t *out, size_t out_cap) {
    if (!tc->enc_inited || !tc->yuv) return -1;
    SSourcePicture pic;
    memset(&pic, 0, sizeof(pic));
    pic.iPicWidth  = tc->enc_w;
    pic.iPicHeight = tc->enc_h;
    pic.iColorFormat = videoFormatI420;
    int w = tc->enc_w, h = tc->enc_h;
    size_t y_sz = (size_t)w * h;
    size_t uv_sz = y_sz / 4;
    pic.pData[0] = tc->yuv;
    pic.pData[1] = tc->yuv + y_sz;
    pic.pData[2] = tc->yuv + y_sz + uv_sz;
    pic.iStride[0] = w;
    pic.iStride[1] = w / 2;
    pic.iStride[2] = w / 2;
    pic.uiTimeStamp = tc->frame_count++ * 33;
    SFrameBSInfo info;
    memset(&info, 0, sizeof(info));
    if ((*tc->enc)->EncodeFrame(tc->enc, &pic, &info) != cmResultSuccess) {
        slog("[avcap] OpenH264 EncodeFrame failed\n");
        return -1;
    }
    if (info.eFrameType == videoFrameTypeSkip) return 0;
    size_t total = 0;
    for (int i = 0; i < info.iLayerNum; i++) {
        const SLayerBSInfo *layer = &info.sLayerInfo[i];
        for (int j = 0; j < layer->iNalCount; j++) {
            int ns = layer->pNalLengthInByte[j];
            if (total + (size_t)ns > out_cap) return -1;
            memcpy(out + total, layer->pBsBuf + layer->pNalLengthInByte[j], (size_t)ns);
            total += (size_t)ns;
        }
    }
    if (total > 0 && !tc->logged_active) {
        tc->logged_active = 1;
        slog("[avcap] Transcode ATIVO: Main/CABAC -> Constrained Baseline/CAVLC (OpenH264)\n");
    }
    return (int)total;
}struct stream_avcap {
    stream_avcap_cfg_t cfg;
    uint64_t vh, ah;
    int v_started, a_started, av_inited, ra_started, use_rp4k, have_enc_mem;
    uint64_t last_idr_ms;
    uint8_t enc_mem[0x50];
    uint8_t *vbuf; size_t vcap;
    uint8_t *abuf; size_t acap;
    struct transcode_ctx tc;
    int transcode_ok;
    uint8_t *xbuf; size_t xcap;
    uint8_t sps[0x80]; size_t sps_len;
    uint8_t pps[0x80]; size_t pps_len;
    float pcm_ring[4096 * 2];
    size_t pcm_frames;
    OpusEncoder *opus;
    int server_opus, server_opus_failed, server_opus_logged;
    uint32_t nothing_episodes;
    uint64_t nothing_reads;
};

static inline void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void cache_sps_pps(stream_avcap_t *c, const uint8_t *nout, const char *tag) {
    uint64_t sl = get64(nout + 0x10);
    uint64_t pl = get64(nout + 0x98);
    if (sl > 0 && sl <= sizeof(c->sps)) {
        memcpy(c->sps, nout + 0x18, (size_t)sl);
        c->sps_len = (size_t)sl;
    }
    if (pl > 0 && pl <= sizeof(c->pps)) {
        memcpy(c->pps, nout + 0xa0, (size_t)pl);
        c->pps_len = (size_t)pl;
    }
    slog("[avcap] %s SPS=%zu B PPS=%zu B\n", tag, c->sps_len, c->pps_len);
}

int stream_avcap_global_init(void) {
    if (g_av.loaded) return 0;
    uint32_t fw_raw = kernel_get_fw_version();
    g_av.is_1360 = (((fw_raw >> 16) & 0xffff) >= 0x1340);
    slog("[avcap] fw=%#x is_1360=%d pid=%d\n", fw_raw, g_av.is_1360, (int)getpid());
    int res = 0;
    pid_t me = getpid();
    sceKernelLoadStartModule("/system/common/lib/libSceLibcInternal.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceIpmi.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceAvSetting.sprx", 0, NULL, 0, NULL, &res);
    int h_ra = sceKernelLoadStartModule("/system/common/lib/libSceResourceArbitrator.sprx", 0, NULL, 0, NULL, &res);
    if (h_ra >= 0) {
        g_av.ra_slot         = (fn_ra_slot_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "rMJnXXj6GIo");
        g_av.ra_change_state = (fn_ra_change_state_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "CYjfezkWcaE");
        g_av.ra_set_cb       = (fn_ra_set_cb_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "kJvjeet+f9I");
        g_av.ra_is_exec      = (fn_ra_is_exec_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "3iZXcGeRgJk");
    }
    int h = sceKernelLoadStartModule("/system/common/lib/libSceAvcap2.sprx", 0, NULL, 0, NULL, &res);
    if (h < 0) { slog("[avcap] LoadStart libSceAvcap2.sprx failed: %#x\n", h); return -1; }
    #define R(f, n) do { g_av.f = (void *)kernel_dynlib_resolve(me, (uint32_t)h, n); \
        if (!g_av.f) { slog("[avcap] FAIL resolve %s (%s)\n", #f, n); return -1; } } while (0)
    R(Initialize, "svzPXluOz8U"); R(Terminate, "gojqghDU+1Y");
    R(GetSupportInformation, "RW88AiwmL+Y"); R(GetVideoOutMode, "DHFDHdKAr9U");
    R(QueryVideoEncoderMemorySize, "Dht3tcbRoEY"); R(AllocateVideoEncoderMemory, "CYgd06bO5q0");
    R(FreeEncoderVideoMemory, "96UQhNnBlxc"); R(OpenVideo, "4jwUgirLFrA");
    R(OpenAudio, "3nHpE7Dp5SE"); R(Start, "8CGNCwBsItI"); R(Stop, "Z5dKK0xnQ8g");
    R(Close, "tR7gPe1i8hw"); R(GetNonVclNalUnitStream, "NeKlrUv+lbY");
    R(GetNonVclNalUnitStream2, "VAFgNc0Pfp8"); R(ReadVideo, "pN0hIQZsMzc");
    R(ReadAudio, "WhsHggqdwcg"); R(RequestKeyFrame, "YaXDckFygvw");
    #undef R
    g_av.loaded = 1;
    slog("[avcap] resolved all libSceAvcap2 + ResourceArbitrator NIDs\n");
    return 0;
}

static int open_audio(stream_avcap_t *c);

stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg) {
    if (!g_av.loaded && stream_avcap_global_init() != 0) return NULL;
    stream_avcap_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->cfg = *cfg;
    const int delta = g_av.is_1360 ? 8 : 0;
    const uint32_t res_code = (cfg->height >= 2160) ? 6u :
                              ((cfg->height >= 1440) ? 5u :
                               ((cfg->height >= 1080) ? 4u : 3u));
    const uint32_t fps_code = (cfg->fps >= 60) ? 1u : 0u;
    const uint32_t fps_num  = (cfg->fps >= 60) ? 60u : 30u;
    const uint32_t bitrate  = cfg->bitrate ? cfg->bitrate : 3500000u;
    c->use_rp4k = (res_code >= 5u);
    int rc = g_av.Initialize();
    if (rc < 0) { slog("[avcap] Initialize failed: %#x\n", rc); goto fail; }
    c->av_inited = 1;
    uint32_t vout_mode = 0;
    rc = g_av.GetVideoOutMode(&vout_mode);
    if (rc < 0) { slog("[avcap] GetVideoOutMode failed: %#x\n", rc); goto fail; }
    uint32_t vsource = 0;
    uint32_t per_frame = (uint32_t)(((uint64_t)bitrate * 1001ULL) / ((uint64_t)fps_num * 1000ULL));

    if (c->use_rp4k) {
        rc = ra4k_acquire();
        if (rc < 0) { slog("[avcap] RA 0xb6 acquire failed: %#x\n", rc); goto fail; }
        c->ra_started = 1;
        uint8_t blk[0x300];
        memset(blk, 0, sizeof(blk));
        const uint32_t sizes[][2] = {
            {0x000, (uint32_t)(0x2e0 + delta)}, {0x008, 0x28}, {0x030, 0x58},
            {0x038, 0x18}, {0x050, 0x10}, {0x060, 0x18}, {0x088, 0x30},
            {0x0b8, (uint32_t)(0xe0 + delta)}, {0x0c0, 0x20}, {0x0e0, 0x20},
            {0x100, 0x20}, {0x120, 0x18}, {(uint32_t)(0x1e8 + delta), 0xf8},
            {(uint32_t)(0x1f0 + delta), 0x28}, {(uint32_t)(0x218 + delta), 0x88},
            {(uint32_t)(0x2a8 + delta), 0x10}, {(uint32_t)(0x2b8 + delta), 0x10},
        };
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
            put32(blk + sizes[i][0], sizes[i][1]);
        put32(blk + 0x014, 2); put32(blk + 0x018, res_code);
        put32(blk + 0x01c, fps_code); put32(blk + 0x020, AVCAP_H264_PROFILE_IDC);
        put32(blk + 0x024, 0); put32(blk + 0x028, RA_FID_REMOTEPLAY_4K);
        put32(blk + 0x040, 1); put32(blk + 0x044, 245760u / fps_num / 60u);
        put32(blk + 0x048, 1); put32(blk + 0x04c, 1400u * 8u);
        put32(blk + 0x058, 1); put32(blk + 0x05c, (cfg->height >= 2160) ? 4u : 9u);
        put32(blk + 0x068, 1); put32(blk + 0x0c8, (uint32_t)((float)bitrate / 1.12f));
        put32(blk + 0x0cc, bitrate); put32(blk + 0x0d0, per_frame);
        put32(blk + 0x0d4, 35u); put32(blk + 0x0d8, 0x33u);
        put32(blk + 0x108, 1); put32(blk + 0x10c, per_frame >> 3);
        put32(blk + 0x128, 1); put32(blk + 0x12c, 25u);
        put32(blk + 0x208 + delta, cfg->width);
        put32(blk + 0x20c + delta, cfg->height);
        memset(blk + 0x218 + delta + 8, 0xff, 0x80);
        put32(blk + 0x2a0 + delta, vout_mode); vsource = 2u;
        put32(blk + 0x2a4 + delta, vsource); put32(blk + 0x2b0 + delta, 1);
        blk[0x2b4 + delta] = 1; blk[0x2c0 + delta] = 1;
        put32(blk + 0x2c4 + delta, 110u);
        rc = g_av.OpenVideo(&c->vh, blk, 0);
        if (rc < 0) { slog("[avcap] OpenVideo(RP4K) failed: %#x\n", rc); goto fail; }

        /* Fetch SPS/PPS for RP4K source (delivered only via GetNonVclNalUnitStream) */
        uint8_t nout[0x1a8] = {0};
        put32(nout + 0x00, sizeof(nout));
        int rc2 = g_av.GetNonVclNalUnitStream(c->vh, nout);
        if (rc2 >= 0) cache_sps_pps(c, nout, "RP4K");
        else slog("[avcap] GetNonVclNalUnitStream(RP4K) failed: %#x\n", rc2);
    } else {
        if (g_av.ra_change_state) {
            int crc = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "RUNNING", 0, (uint32_t)getpid());
            slog("[avcap] RA ChangeState(165, RUNNING) -> %#x\n", crc);
            if (crc >= 0) c->ra_started = 1;
        }
        if (g_av.ra_slot) {
            uint32_t slot = 0xffffffffu, x = 0;
            int srs = g_av.ra_slot(RA_FID_SCREEN_SHARE, &slot, &x);
            slog("[avcap] RA slot(165) -> rc=%#x slot=%#x\n", srs, slot);
        }
        uint8_t nreq[0x28] = {0}, nout[0x1a8] = {0};
        put64(nreq + 0x00, 0x28); put32(nreq + 0x08, 0);
        put32(nreq + 0x0c, 5); put32(nreq + 0x10, res_code);
        put32(nreq + 0x14, fps_code); put32(nreq + 0x18, AVCAP_H264_PROFILE_IDC);
        put32(nreq + 0x1c, 0); put32(nreq + 0x20, RA_FID_SCREEN_SHARE);
        int rc2 = g_av.GetNonVclNalUnitStream2(nreq, nout);
        if (rc2 >= 0) cache_sps_pps(c, nout, "ShareScreen");
        else slog("[avcap] GetNonVclNalUnitStream2 failed: %#x\n", rc2);
        uint8_t q[0x90];
        memset(q, 0, sizeof(q));
        put64(q + 0x00, 0x90); put64(q + 0x08, 0x28);
        put32(q + 0x10, 0); put32(q + 0x14, 5); put32(q + 0x18, res_code);
        put32(q + 0x1c, fps_code); put32(q + 0x20, AVCAP_H264_PROFILE_IDC);
        put32(q + 0x24, 0); put32(q + 0x28, RA_FID_SCREEN_SHARE);
        put64(q + 0x30, 0x58); put64(q + 0x38, 0x18); put64(q + 0x50, 0x10);
        q[0x58] = 1; put32(q + 0x5c, 9); put64(q + 0x60, 0x18);
        q[0x68] = 1; put32(q + 0x6c, 0xdc);
        uint64_t size_a = 0, size_b = 0;
        rc = g_av.QueryVideoEncoderMemorySize(q, &size_a, &size_b);
        if (rc < 0 || size_a == 0) {
            slog("[avcap] QueryVideoEncoderMemorySize failed: %#x\n", rc); goto fail;
        }
        put64(c->enc_mem + 0x00, 0x50); put32(c->enc_mem + 0x08, 1);
        rc = g_av.AllocateVideoEncoderMemory(size_a, size_b, c->enc_mem + 0x10, c->enc_mem + 0x30);
        if (rc < 0) { slog("[avcap] AllocateVideoEncoderMemory failed: %#x\n", rc); goto fail; }
        c->have_enc_mem = 1;
        uint8_t blk[0x300];
        memset(blk, 0, sizeof(blk));
        put64(blk + 0x000, (uint64_t)(0x2e0 + delta)); put64(blk + 0x008, 0x28);
        put32(blk + 0x010, 0); put32(blk + 0x014, 5);
        put32(blk + 0x018, res_code); put32(blk + 0x01c, fps_code);
        put32(blk + 0x020, AVCAP_H264_PROFILE_IDC); put32(blk + 0x024, 0);
        put32(blk + 0x028, RA_FID_SCREEN_SHARE);
        put64(blk + 0x030, 0x58); put64(blk + 0x038, 0x18);
        put64(blk + 0x050, 0x10); blk[0x058] = 1; put32(blk + 0x05c, 9);
        put64(blk + 0x060, 0x18); blk[0x068] = 1; put32(blk + 0x06c, 0xdc);
        put64(blk + 0x088, 0x30); put32(blk + 0x090, 0xdc);
        put64(blk + 0x0b8, (uint64_t)(0xe0 + delta)); put64(blk + 0x0c0, 0x20);
        put32(blk + 0x0c8, bitrate); put32(blk + 0x0cc, bitrate);
        put32(blk + 0x0d0, per_frame); put32(blk + 0x0d4, 0x23);
        put32(blk + 0x0d8, 0x33); put64(blk + 0x100, 0x20);
        blk[0x108] = 0; put32(blk + 0x10c, per_frame >> 3);
        memcpy(blk + 0x198 + delta, c->enc_mem, 0x50);
        put64(blk + 0x1e8 + delta, 8);
        put32(blk + 0x2a0 + delta, vout_mode);
        vsource = (vout_mode & 1) ? 5u : ((vout_mode & 2) ? 7u : 1u);
        if (cfg->full_screen) vsource++;
        put32(blk + 0x2a4 + delta, vsource);
        blk[0x2b4 + delta] = 1;
        rc = g_av.OpenVideo(&c->vh, blk, 0);
        if (rc < 0) { slog("[avcap] OpenVideo failed: %#x\n", rc); goto fail; }
    }
    rc = g_av.Start(c->vh);
    if (rc < 0) { slog("[avcap] Start(video) failed: %#x\n", rc); goto fail; }
    c->v_started = 1;
    g_av.RequestKeyFrame(c->vh);

    if (transcode_init(&c->tc, cfg->width, cfg->height) == 0) {
        c->transcode_ok = 1;
        c->xcap = (size_t)cfg->width * cfg->height * 2;
        c->xbuf = (uint8_t *)aligned_alloc(64, c->xcap);
        if (!c->xbuf) {
            slog("[avcap] falha ao alocar xbuf; transcode OFF\n");
            c->transcode_ok = 0;
            transcode_teardown(&c->tc);
        }
    } else {
        slog("[avcap] transcode init falhou; video ficara Main/CABAC\n");
    }
    rc = open_audio(c);
    if (rc < 0) slog("[avcap] audio capture not available yet: %#x\n", rc);
    c->vcap = (res_code >= 5) ? 0x300000 : 0x17e800;
    c->vbuf = aligned_alloc(64, c->vcap);
    c->acap = 0x2000;
    c->abuf = aligned_alloc(64, c->acap);
    if (!c->vbuf || !c->abuf) goto fail;
    slog("[avcap] opened %ux%u@%u source=%u transcode=%d\n",
         cfg->width, cfg->height, fps_num, vsource, c->transcode_ok);
    return c;
fail:
    stream_avcap_close(c);
    return NULL;
}#define AVCAP_ERR_BUSY ((int)0x81950008)
#define AVCAP_AUDIO_PCM  0u
#define AVCAP_AUDIO_OPUS 2u

static int open_audio_fmt(stream_avcap_t *c, uint32_t fmt, uint64_t *out_ah) {
    uint8_t ap[0x38] = {0};
    put64(ap + 0x00, 0x38); put64(ap + 0x08, 0x18);
    if (c->use_rp4k) {
        put32(ap + 0x10, 2); put32(ap + 0x14, 2);
        put32(ap + 0x18, AVCAP_AUDIO_PCM); put32(ap + 0x1c, RA_FID_REMOTEPLAY_4K);
    } else {
        put32(ap + 0x10, 0); put32(ap + 0x14, 5); put32(ap + 0x18, fmt);
        if (fmt == AVCAP_AUDIO_OPUS) {
            put32(ap + 0x1c, RA_FID_SCREEN_SHARE);
            put32(ap + 0x28, c->cfg.audio_bps ? c->cfg.audio_bps : 128000u);
            put32(ap + 0x30, 0);
        }
    }
    uint64_t ah = 0;
    int rc = g_av.OpenAudio(&ah, ap, 0);
    if (rc < 0) return rc;
    rc = g_av.Start(ah);
    if (rc < 0) { g_av.Close(ah); return rc; }
    *out_ah = ah;
    return 0;
}

static int open_audio(stream_avcap_t *c) {
    uint64_t ah = 0;
    int rc;
    if (!c->use_rp4k && !c->server_opus_failed) {
        rc = open_audio_fmt(c, AVCAP_AUDIO_OPUS, &ah);
        if (rc == 0) { c->ah = ah; c->a_started = 1; c->server_opus = 1; return 0; }
        if (rc == AVCAP_ERR_BUSY) return rc;
        c->server_opus_failed = 1;
    }
    rc = open_audio_fmt(c, AVCAP_AUDIO_PCM, &ah);
    if (rc < 0) return rc;
    c->ah = ah; c->a_started = 1; c->server_opus = 0;
    if (!c->opus) {
        int oerr = 0;
        c->opus = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &oerr);
        if (c->opus && oerr == OPUS_OK) {
            opus_encoder_ctl(c->opus, OPUS_SET_BITRATE(c->cfg.audio_bps ? (opus_int32)c->cfg.audio_bps : 128000));
            opus_encoder_ctl(c->opus, OPUS_SET_COMPLEXITY(5));
            opus_encoder_ctl(c->opus, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        } else slog("[avcap] opus_encoder_create failed: %d\n", oerr);
    }
    return 0;
}

int stream_avcap_ensure_audio(stream_avcap_t *c) {
    if (!c) return 0;
    if (c->a_started) return 1;
    if (open_audio(c) < 0) return 0;
    slog("[avcap] audio capture opened\n");
    return 1;
}

void stream_avcap_close(stream_avcap_t *c) {
    if (!c) return;
    if (c->v_started && c->vh) g_av.Stop(c->vh);
    if (c->vh) g_av.Close(c->vh);
    if (c->a_started && c->ah) g_av.Stop(c->ah);
    if (c->ah) g_av.Close(c->ah);
    if (c->have_enc_mem) g_av.FreeEncoderVideoMemory(c->enc_mem + 0x10, c->enc_mem + 0x30);
    if (c->av_inited) g_av.Terminate();
    if (c->ra_started) {
        if (c->use_rp4k) ra4k_release();
        else if (g_av.ra_change_state)
            g_av.ra_change_state(RA_FID_SCREEN_SHARE, "STOP", 0, (uint32_t)getpid());
    }
    if (c->opus) opus_encoder_destroy(c->opus);
    transcode_teardown(&c->tc);
    free(c->vbuf); free(c->abuf); free(c->xbuf); free(c);
}

void stream_avcap_request_keyframe(stream_avcap_t *c) {
    if (c && c->v_started && c->vh) {
        int rc = g_av.RequestKeyFrame(c->vh);
        if (rc < 0) slog("[avcap] RequestKeyFrame failed: %#x\n", rc);
    }
}

#define AVCAP_NOTHING_YET     ((int)0x81950002)
#define AVCAP_NOTHING_WAIT_MS 2000u

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int stream_avcap_read_video(stream_avcap_t *c,
                            uint8_t *out, size_t out_cap,
                            int *is_keyframe, uint64_t *pts_us) {
    if (!c || !c->v_started) return -1;
    uint8_t info[0x70] = {0};
    int n = g_av.ReadVideo(c->vh, c->vbuf, c->vcap, info, 0);
    if (n == AVCAP_NOTHING_YET) {
        uint64_t t0 = mono_ms();
        uint32_t reads = 0;
        do {
            reads++;
            usleep(1000);
            memset(info, 0, sizeof(info));
            n = g_av.ReadVideo(c->vh, c->vbuf, c->vcap, info, 0);
        } while (n == AVCAP_NOTHING_YET && mono_ms() - t0 < AVCAP_NOTHING_WAIT_MS);
        c->nothing_episodes++;
        c->nothing_reads += reads;
        if (n == AVCAP_NOTHING_YET) return n;
    }
    if (n == (int)0x8195000e) return 0;
    if (n < 0) return n;
    uint64_t now = mono_ms();

    if (c->transcode_ok && c->xbuf) {
        uint64_t nothing_t0 = 0;
        int reads = 0;
        while (1) {
            int dec = transcode_decode_frame(&c->tc,
                                             c->sps, c->sps_len,
                                             c->pps, c->pps_len,
                                             c->vbuf, (size_t)n);
            if (dec < 0) return dec;
            if (dec == 1) {
                int out_n = transcode_encode_frame(&c->tc, c->xbuf, c->xcap);
                if (out_n > 0) {
                    int out_key = 0;
                    for (int i = 0; i + 3 < out_n; i++) {
                        if (c->xbuf[i] == 0 && c->xbuf[i+1] == 0 && c->xbuf[i+2] == 1) {
                            int t = c->xbuf[i+3] & 0x1f;
                            if (t == 5) { out_key = 1; break; }
                            if (t == 1) break;
                        }
                    }
                    if (is_keyframe) *is_keyframe = out_key;
                    if (pts_us) *pts_us = get64(info + 0x00);
                    uint64_t now2 = mono_ms();
                    if (!out_key) {
                        if (now2 - c->last_idr_ms >= 2000u) {
                            c->last_idr_ms = now2;
                            stream_avcap_request_keyframe(c);
                        }
                    } else {
                        c->last_idr_ms = now2;
                    }
                    if ((size_t)out_n > out_cap) return -1;
                    memcpy(out, c->xbuf, (size_t)out_n);
                    return out_n;
                }
            }
            memset(info, 0, sizeof(info));
            n = g_av.ReadVideo(c->vh, c->vbuf, c->vcap, info, 0);
            reads++;
            if (n == AVCAP_NOTHING_YET) {
                if (nothing_t0 == 0) nothing_t0 = mono_ms();
                else if (mono_ms() - nothing_t0 >= AVCAP_NOTHING_WAIT_MS) {
                    slog("[avcap] transcode: %ums of nothing-yet, ending capture (reads=%d)\n",
                         AVCAP_NOTHING_WAIT_MS, reads);
                    return AVCAP_NOTHING_YET;
                }
                usleep(1000);
                continue;
            }
            nothing_t0 = 0;
            if (n == (int)0x8195000e) continue;
            if (n < 0) return n;
        }
    }

    int key = 0;
    for (int i = 0; i + 3 < n; i++) {
        if (c->vbuf[i] == 0 && c->vbuf[i+1] == 0 && c->vbuf[i+2] == 1) {
            int t = c->vbuf[i+3] & 0x1f;
            if (t == 5 || t == 1) { key = (t == 5); break; }
            i += 2;
        }
    }
    if (is_keyframe) *is_keyframe = key;
    if (pts_us) *pts_us = get64(info + 0x00);
    if (key) c->last_idr_ms = now;
    if (!key && now - c->last_idr_ms >= AVCAP_IDR_INTERVAL) {
        c->last_idr_ms = now;
        stream_avcap_request_keyframe(c);
    }
    if ((size_t)n > out_cap) return -1;
    memcpy(out, c->vbuf, (size_t)n);
    return n;
}

static int read_server_opus(stream_avcap_t *c, uint8_t *out, size_t out_cap) {
    uint8_t ainfo[0x10] = {0};
    int n = g_av.ReadAudio(c->ah, c->abuf, c->acap, ainfo, 0);
    if (n < 0) return n;
    int ok = (n > 0 && (size_t)n <= out_cap && n <= 1275 &&
              (c->abuf[0] >> 3) >= 16 && (c->abuf[0] & 3) == 0);
    if (!ok) {
        slog("[avcap] audio: pacote nao e Opus frame unico (n=%d); fallback PCM\n", n);
        g_av.Stop(c->ah); g_av.Close(c->ah);
        c->ah = 0; c->a_started = 0; c->server_opus = 0; c->server_opus_failed = 1;
        return 0;
    }
    memcpy(out, c->abuf, (size_t)n);
    return n;
}

int stream_avcap_read_audio_opus(stream_avcap_t *c,
                                 uint8_t *out, size_t out_cap) {
    if (!c || !c->a_started) return -1;
    if (c->server_opus) return read_server_opus(c, out, out_cap);
    if (!c->opus) return -1;
    while (c->pcm_frames < 960) {
        uint8_t ainfo[0x10] = {0};
        int n = g_av.ReadAudio(c->ah, c->abuf, c->acap, ainfo, 0);
        if (n < 0) return n;
        size_t got = (size_t)n / (2 * sizeof(float));
        if (c->pcm_frames + got > 4096) c->pcm_frames = 0;
        memcpy(c->pcm_ring + c->pcm_frames * 2, c->abuf, got * 2 * sizeof(float));
        c->pcm_frames += got;
    }
    int enc = opus_encode_float(c->opus, c->pcm_ring, 960, out, (opus_int32)out_cap);
    c->pcm_frames -= 960;
    if (c->pcm_frames > 0)
        memmove(c->pcm_ring, c->pcm_ring + 960 * 2, c->pcm_frames * 2 * sizeof(float));
    return enc;
}
