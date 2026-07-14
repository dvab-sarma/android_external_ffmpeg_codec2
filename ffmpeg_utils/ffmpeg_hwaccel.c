#define DEBUG_HWACCEL 0
#define LOG_TAG "HWACCEL"
#include <cutils/log.h>
#include <cutils/properties.h>

#include "ffmpeg_hwaccel.h"
#include "libavutil/hwcontext_drm.h"

int ffmpeg_hwaccel_init(AVCodecContext *avctx) {
    if (!property_get_bool("persist.vendor.ffmpeg_codec2.v4l2.h265", 0))
        return 0;

    const AVCodec *codec = avcodec_find_decoder(avctx->codec_id);
    if (!codec) { ALOGE("ffmpeg_hwaccel_init: codec %d not found", avctx->codec_id); return 0; }

    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) break;
        if (av_hwdevice_ctx_create(&avctx->hw_device_ctx,
                                   cfg->device_type, NULL, NULL, 0) < 0) {
            ALOGD_IF(DEBUG_HWACCEL, "ffmpeg_hwaccel_init: HW device %s unavailable",
                     av_hwdevice_get_type_name(cfg->device_type));
            continue;
        }
        av_opt_set_int(avctx, "refcounted_frames", 1, 0);
        avctx->thread_count = 1;
        ALOGD("ffmpeg_hwaccel_init: %p [%s] hw=%s", avctx, codec->name,
              av_hwdevice_get_type_name(cfg->device_type));
        break;
    }
    if (!avctx->hw_device_ctx)
        ALOGD("ffmpeg_hwaccel_init: no HW accel for %s", codec->name);
    return 0;
}

void ffmpeg_hwaccel_deinit(AVCodecContext *avctx __unused) {}

int ffmpeg_hwaccel_get_frame(AVCodecContext *avctx, AVFrame *frame) {
    if (!frame->hw_frames_ctx) {
        /* Already in system memory — nothing to do. */
        return 0;
    }

    const bool use_rga = property_get_bool("vendor.ffmpeg.use_rga", 0);

    AVFrame *output = av_frame_alloc();
    if (!output) return AVERROR(ENOMEM);

    int err;

    if (use_rga) {

        if (frame->format == AV_PIX_FMT_DRM_PRIME && frame->data[0]) {
            const AVDRMFrameDescriptor *drm =
                (const AVDRMFrameDescriptor *)frame->data[0];
            if (drm->nb_objects >= 1 && drm->objects[0].fd >= 0) {
                err = av_frame_ref(output, frame);
                if (err < 0) {
                    ALOGE("ffmpeg_hwaccel_get_frame: av_frame_ref(DRM_PRIME) failed "
                          "%d, falling back to CPU download",
                          err);
                    av_frame_unref(output);
                    goto cpu_download;
                }
                ALOGD_IF(DEBUG_HWACCEL,
                         "ffmpeg_hwaccel_get_frame: RGA path using native DRM_PRIME "
                         "(decoder export fd=%d)",
                         drm->objects[0].fd);
                if (property_get_bool("vendor.ffmpeg.rga_debug", 0)) {
                    ALOGD("rgadbg: hwaccel DRM_PRIME ref %dx%d fd=%d nb_obj=%d nb_layers=%d",
                          frame->width, frame->height, drm->objects[0].fd,
                          drm->nb_objects, drm->nb_layers);
                }
                goto done;
            }
        }

        ALOGW("ffmpeg_hwaccel_get_frame: RGA wanted DRM_PRIME but frame has no "
              "usable AVDRMFrameDescriptor export (format=%d); falling back to CPU download",
              frame->format);

    }

cpu_download:;

    {
        int is_10bit = 0;
        if (avctx->profile == AV_PROFILE_HEVC_MAIN_10 ||
            avctx->profile == AV_PROFILE_VP9_2) {
            is_10bit = 1;
        } else if (avctx->codec_id == AV_CODEC_ID_AV1) {
            const AVPixFmtDescriptor *desc =
                av_pix_fmt_desc_get(avctx->sw_pix_fmt);
            if (desc && desc->comp[0].depth > 8) is_10bit = 1;
            else if (avctx->bits_per_raw_sample > 8) is_10bit = 1;
        }
        output->format = is_10bit ? AV_PIX_FMT_NV15 : AV_PIX_FMT_NV12;
    }

    err = av_hwframe_transfer_data(output, frame, 0);
    if (err < 0) goto fail;

done:
    err = av_frame_copy_props(output, frame);
    if (err < 0) goto fail;

    av_frame_unref(frame);
    av_frame_move_ref(frame, output);
    av_frame_free(&output);
    return 0;

fail:
    av_frame_free(&output);
    return err;
}
