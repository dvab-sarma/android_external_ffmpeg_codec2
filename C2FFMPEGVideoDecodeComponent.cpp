/*
 * Copyright 2022 Michael Goffioul <michael.goffioul@gmail.com>
 * Copyright 2026 Venkata Atchuta Bheemeswara Sarma Darbha <vdarbha0473@gmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "C2FFMPEGVideoDecodeComponent"
#include <android-base/properties.h>
#include <atomic>
#include <log/log.h>
#include <algorithm>

#include <SimpleC2Interface.h>
#include "C2FFMPEGVideoDecodeComponent.h"
#include "ffmpeg_hwaccel.h"
#include "ffmpeg_rga.h"
#include "libavutil/hwcontext_drm.h"

#ifndef DRM_FORMAT_NV15
#define DRM_FORMAT_NV15 (('N') | ('V' << 8) | ('1' << 16) | ('5' << 24))
#endif

#define DEBUG_FRAMES    0
#define DEBUG_WORKQUEUE 0
#define DEBUG_EXTRADATA 0

namespace android {

C2FFMPEGVideoDecodeComponent::C2FFMPEGVideoDecodeComponent(
        const C2FFMPEGComponentInfo* componentInfo,
        const std::shared_ptr<C2FFMPEGVideoDecodeInterface>& intf)
    : SimpleC2Component(std::make_shared<SimpleInterface<C2FFMPEGVideoDecodeInterface>>(componentInfo->name, 0, intf)),
      mInfo(componentInfo),
      mIntf(intf),
      mCodecID(componentInfo->codecID),
      mCtx(NULL),
      mImgConvertCtx(NULL),
      mFrame(NULL),
      mPacket(NULL),
      mRgaSession(NULL),
      mFFMPEGInitialized(false),
      mCodecAlreadyOpened(false),
      mExtradataReady(false),
      mEOSSignalled(false) {
    ALOGD("C2FFMPEGVideoDecodeComponent: mediaType = %s", componentInfo->mediaType);
}

C2FFMPEGVideoDecodeComponent::~C2FFMPEGVideoDecodeComponent() {
    ALOGD("~C2FFMPEGVideoDecodeComponent: mCtx = %p", mCtx);
    onRelease();
}

c2_status_t C2FFMPEGVideoDecodeComponent::initDecoder() {
    if (!mFFMPEGInitialized) {
        if (initFFmpeg() != C2_OK) {
            ALOGE("initDecoder: FFMPEG initialization failed.");
            return C2_NO_INIT;
        }
        mFFMPEGInitialized = true;
    }

    mCtx = avcodec_alloc_context3(NULL);
    if (!mCtx) {
        ALOGE("initDecoder: avcodec_alloc_context failed.");
        return C2_NO_MEMORY;
    }

    C2StreamPictureSizeInfo::output size(0u, 320, 240);
    c2_status_t err = mIntf->query({ &size }, {}, C2_DONT_BLOCK, nullptr);
    if (err != C2_OK) {
        ALOGE("initDecoder: cannot query picture size, err = %d", err);
    }

    mCtx->codec_type     = AVMEDIA_TYPE_VIDEO;
    mCtx->codec_id       = mCodecID;
    mCtx->extradata_size = 0;
    mCtx->extradata      = NULL;
    mCtx->width          = size.width;
    mCtx->height         = size.height;

    ALOGD("initDecoder: %p [%s], %d x %d, %s",
          mCtx, avcodec_get_name(mCtx->codec_id),
          size.width, size.height, mInfo->mediaType);
    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::openDecoder() {
    if (mCodecAlreadyOpened) return C2_OK;

#if DEBUG_EXTRADATA
    ALOGD("openDecoder: extradata_size = %d", mCtx->extradata_size);
#endif
    mExtradataReady = true;

    mCtx->codec = avcodec_find_decoder(mCtx->codec_id);
    if (!mCtx->codec) {
        ALOGE("openDecoder: ffmpeg video decoder failed to find codec %d", mCtx->codec_id);
        return C2_NOT_FOUND;
    }

    mCtx->workaround_bugs   = 1;
    mCtx->idct_algo         = 0;
    mCtx->skip_frame        = AVDISCARD_DEFAULT;
    mCtx->skip_idct         = AVDISCARD_DEFAULT;
    mCtx->skip_loop_filter  = AVDISCARD_DEFAULT;
    mCtx->error_concealment = 3;
    mCtx->thread_count      = base::GetIntProperty("debug.ffmpeg_codec2.threads", 0);

    if (base::GetBoolProperty("debug.ffmpeg_codec2.fast", false)) {
        mCtx->flags2 |= AV_CODEC_FLAG2_FAST;
    }

    ffmpeg_hwaccel_init(mCtx);

    ALOGD("openDecoder: opening ffmpeg decoder(%s): threads = %d, hw = %s",
          avcodec_get_name(mCtx->codec_id), mCtx->thread_count,
          mCtx->hw_device_ctx ? "yes" : "no");

    int err = avcodec_open2(mCtx, mCtx->codec, NULL);
    if (err < 0) {
        ALOGE("openDecoder: ffmpeg video decoder failed to initialize. (%s)", av_err2str(err));
        return C2_NO_INIT;
    }
    mCodecAlreadyOpened = true;

    ALOGD("openDecoder: open ffmpeg video decoder(%s) profile(%s) success, caps = %08x",
          avcodec_get_name(mCtx->codec_id),
          avcodec_profile_name(mCtx->codec_id, mCtx->profile),
          mCtx->codec->capabilities);

    mFrame = av_frame_alloc();
    if (!mFrame) {
        ALOGE("openDecoder: oom for video frame");
        return C2_NO_MEMORY;
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::deInitDecoder() {
    ALOGD("%p deInitDecoder: %p", this, mCtx);

    if (mRgaSession) {
        ffmpeg_rga_session_destroy(mRgaSession);
        mRgaSession = NULL;
    }
    if (mCtx) {
        if (avcodec_is_open(mCtx)) {
            avcodec_flush_buffers(mCtx);
        }
        ffmpeg_hwaccel_deinit(mCtx);
        avcodec_free_context(&mCtx);
        mCodecAlreadyOpened = false;
    }
    if (mFrame) {
        av_frame_free(&mFrame);
        mFrame = NULL;
    }
    if (mPacket) {
        av_packet_free(&mPacket);
        mPacket = NULL;
    }
    if (mImgConvertCtx) {
        sws_freeContext(mImgConvertCtx);
        mImgConvertCtx = NULL;
    }
    mEOSSignalled   = false;
    mExtradataReady = false;
    mPendingWorkQueue.clear();
}

c2_status_t C2FFMPEGVideoDecodeComponent::processCodecConfig(C2ReadView* inBuffer) {
    int orig_extradata_size = mCtx->extradata_size;
    int add_extradata_size  = inBuffer->capacity();

#if DEBUG_EXTRADATA
    ALOGD("processCodecConfig: add = %u, current = %d",
          add_extradata_size, orig_extradata_size);
#endif
    if (!mExtradataReady) {
        mCtx->extradata_size += add_extradata_size;
        mCtx->extradata = (uint8_t*)realloc(mCtx->extradata,
                                             mCtx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!mCtx->extradata) {
            ALOGE("processCodecConfig: ffmpeg video decoder failed to alloc extradata memory.");
            return C2_NO_MEMORY;
        }
        memcpy(mCtx->extradata + orig_extradata_size,
               inBuffer->data(), add_extradata_size);
        memset(mCtx->extradata + mCtx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    } else {
        ALOGW("processCodecConfig: decoder is already opened, ignoring...");
    }
    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::sendInputBuffer(
        C2ReadView* inBuffer, int64_t timestamp) {
    if (!mPacket) {
        mPacket = av_packet_alloc();
        if (!mPacket) {
            ALOGE("sendInputBuffer: oom for video packet");
            return C2_NO_MEMORY;
        }
    }

    mPacket->data = inBuffer ? const_cast<uint8_t*>(inBuffer->data()) : NULL;
    mPacket->size = inBuffer ? inBuffer->capacity() : 0;
    mPacket->pts  = timestamp;
    mPacket->dts  = AV_NOPTS_VALUE;

    int err = avcodec_send_packet(mCtx, mPacket);
    av_packet_unref(mPacket);

    if (err < 0) {
        ALOGE("sendInputBuffer: failed to send data (%d) to decoder: %s (%08x)",
              inBuffer->capacity(), av_err2str(err), err);
        if (err == AVERROR(EAGAIN)) {
            ALOGD("sendInputBuffer: returning C2_BAD_STATE");
            return C2_BAD_STATE;
        }
    }
    return C2_OK;
}

c2_status_t C2FFMPEGVideoDecodeComponent::receiveFrame(bool* hasPicture) {
    int err = avcodec_receive_frame(mCtx, mFrame);

    *hasPicture = false;
    if (err == 0) {
        err = ffmpeg_hwaccel_get_frame(mCtx, mFrame);
        if (err == 0) {
            *hasPicture = true;
        } else {
            ALOGE("receiveFrame: failed to receive frame from HW decoder err = %d", err);
        }
    } else if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
        ALOGE("receiveFrame: failed to receive frame from decoder err = %d", err);
    }
    return C2_OK;
}


c2_status_t C2FFMPEGVideoDecodeComponent::getOutputBuffer(C2GraphicView* outBuffer,
                                                          const C2GraphicBlock* block) {
    C2PlanarLayout layout = outBuffer->layout();

    uint8_t* dst_y  = outBuffer->data()[C2PlanarLayout::PLANE_Y];
    uint8_t* dst_uv = outBuffer->data()[C2PlanarLayout::PLANE_U]; /* interleaved UV for NV12 */
    int y_stride    = layout.planes[C2PlanarLayout::PLANE_Y].rowInc;
    int uv_stride   = layout.planes[C2PlanarLayout::PLANE_U].rowInc;

    const auto& uPlane = layout.planes[C2PlanarLayout::PLANE_U];
    const bool  dst_is_semi_planar = (uPlane.colInc == 2); /* NV12: interleaved UV */

    ALOGD("getOutputBuffer: src=%s %dx%d dst semi_planar=%d y_stride=%d uv_stride=%d",
          av_get_pix_fmt_name((AVPixelFormat)mFrame->format),
          mFrame->width, mFrame->height,
          dst_is_semi_planar, y_stride, uv_stride);


    if (mFrame->format == AV_PIX_FMT_DRM_PRIME) {
        if (!mFrame->data[0]) {
            ALOGE("getOutputBuffer: DRM_PRIME frame but data[0] is NULL");
            return C2_CORRUPTED;
        }

        const AVDRMFrameDescriptor* desc =
            reinterpret_cast<const AVDRMFrameDescriptor*>(mFrame->data[0]);

        if (desc->nb_objects < 1 || desc->objects[0].fd < 0) {
            ALOGE("getOutputBuffer: DRM_PRIME descriptor has no valid fd");
            return C2_CORRUPTED;
        }


        const native_handle_t* nh =
            reinterpret_cast<const native_handle_t*>(block->handle());
        if (!nh || nh->numFds < 1) {
            ALOGE("getOutputBuffer: native_handle numFds=%d", nh ? nh->numFds : -1);
            return C2_CORRUPTED;
        }
        const int dst_fd = nh->data[0];

        if (!mRgaSession) {
            char serr[256] = {};
            mRgaSession = ffmpeg_rga_session_create(serr, sizeof(serr));
            if (!mRgaSession) {
                ALOGE("getOutputBuffer: ffmpeg_rga_session_create: %s", serr);
                return C2_NO_INIT;
            }
        }

        char cerr[256] = {};
        int ret;
        const bool is_nv15 = (desc->nb_layers >= 1 &&
                               desc->layers[0].format == DRM_FORMAT_NV15);
        if (is_nv15) {
            ALOGD("getOutputBuffer: RGA NV15→NV12 src_fd=%d dst_fd=%d %dx%d",
                  desc->objects[0].fd, dst_fd, mFrame->width, mFrame->height);
            ret = ffmpeg_rga_session_convert_nv15_to_nv12(
                    mRgaSession, desc, dst_fd,
                    mFrame->width, mFrame->height,
                    y_stride,
                    cerr, sizeof(cerr));
        } else {
            ALOGD("getOutputBuffer: RGA NV12M→NV12 y_fd=%d uv_fd=%d dst_fd=%d %dx%d",
                  desc->objects[0].fd,
                  desc->nb_objects >= 2 ? desc->objects[1].fd : desc->objects[0].fd,
                  dst_fd, mFrame->width, mFrame->height);
            ret = ffmpeg_rga_session_convert_nv12m_to_nv12(
                    mRgaSession, desc, dst_fd,
                    mFrame->width, mFrame->height,
                    y_stride,
                    cerr, sizeof(cerr));
        }
        if (ret != 0) {
            ALOGE("getOutputBuffer: RGA failed ret=%d msg=\"%s\"",
                  ret, cerr[0] ? cerr : "(empty)");
            return C2_CORRUPTED;
        }
        return C2_OK;
    }

    if (mFrame->format != AV_PIX_FMT_NV12) {
        ALOGW("getOutputBuffer: unexpected CPU frame format %s — skipping",
              av_get_pix_fmt_name((AVPixelFormat)mFrame->format));
        return C2_OK;
    }

    const int H = mFrame->height;
    const int W = mFrame->width;

    if (dst_is_semi_planar) {

        ALOGD("getOutputBuffer: CPU NV12 => NV12");
        const int y_bytes  = std::min(mFrame->linesize[0], y_stride);
        const int uv_bytes = std::min(mFrame->linesize[1], uv_stride);
        for (int y = 0; y < H; y++)
            memcpy(dst_y  + (size_t)y * y_stride,
                   mFrame->data[0] + (size_t)y * mFrame->linesize[0], (size_t)y_bytes);
        for (int y = 0; y < H / 2; y++)
            memcpy(dst_uv + (size_t)y * uv_stride,
                   mFrame->data[1] + (size_t)y * mFrame->linesize[1], (size_t)uv_bytes);
    } else {

        ALOGD("getOutputBuffer: CPU NV12 => I420 (deinterleave fallback)");
        uint8_t* dst_u = outBuffer->data()[C2PlanarLayout::PLANE_U];
        uint8_t* dst_v = outBuffer->data()[C2PlanarLayout::PLANE_V];
        int u_stride   = layout.planes[C2PlanarLayout::PLANE_U].rowInc;
        int v_stride   = layout.planes[C2PlanarLayout::PLANE_V].rowInc;
        const int y_bytes = std::min(mFrame->linesize[0], y_stride);
        for (int y = 0; y < H; y++)
            memcpy(dst_y + (size_t)y * y_stride,
                   mFrame->data[0] + (size_t)y * mFrame->linesize[0], (size_t)y_bytes);
        for (int y = 0; y < H / 2; y++) {
            const uint8_t* s = mFrame->data[1] + (size_t)y * mFrame->linesize[1];
            uint8_t* pu = dst_u + (size_t)y * u_stride;
            uint8_t* pv = dst_v + (size_t)y * v_stride;
            for (int x = 0; x < W / 2; x++) { pu[x] = s[2*x]; pv[x] = s[2*x+1]; }
        }
    }

    return C2_OK;
}


static void fillEmptyWork(const std::unique_ptr<C2Work>& work) {
    work->worklets.front()->output.flags =
        (C2FrameData::flags_t)(work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
    work->result = C2_OK;
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: drop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(),
          work->input.ordinal.timestamp.peeku());
#endif
}

static bool comparePendingWork(const PendingWork& w1, const PendingWork& w2) {
    return w1.second < w2.second;
}

void C2FFMPEGVideoDecodeComponent::pushPendingWork(const std::unique_ptr<C2Work>& work) {
    uint32_t outputDelay = mIntf->getOutputDelay();

    if (mPendingWorkQueue.size() >= outputDelay) {
        uint32_t newOutputDelay = outputDelay;
        std::vector<std::unique_ptr<C2Param>> configUpdate;
        uint32_t frameSize = mFrame->height * mFrame->width;

        switch (mCtx->codec_id) {
            case AV_CODEC_ID_HEVC:
            case AV_CODEC_ID_H264:
                if (frameSize <= RKVDEC_1080P_PIXELS) {
                    newOutputDelay = (outputDelay >= 8u) ? 16u : 8u;
                } else if (frameSize <= RKVDEC_4K_PIXELS) {
                    newOutputDelay = (outputDelay >= 16u) ? 32u : 16u;
                } else if (frameSize <= RKVDEC_8K_PIXELS) {
                    if (outputDelay >= 32u)      newOutputDelay = 64u;
                    else if (outputDelay >= 16u) newOutputDelay = 32u;
                    else                         newOutputDelay = 16u;
                }
                break;
            default:
                break;
        }

        if (newOutputDelay != outputDelay) {
            C2PortActualDelayTuning::output delay(newOutputDelay);
            std::vector<std::unique_ptr<C2SettingResult>> failures;
            int err = mIntf->config({ &delay }, C2_MAY_BLOCK, &failures);
            if (err == C2_OK) {
                ALOGD("WorkQueue: queue full, output delay set to %u", newOutputDelay);
                configUpdate.push_back(C2Param::Copy(delay));
            } else {
                ALOGE("WorkQueue: output delay update to %u failed err = %d",
                      newOutputDelay, err);
            }
        }

        auto fillWithConfig = [&configUpdate](const std::unique_ptr<C2Work>& w) {
            fillEmptyWork(w);
            w->worklets.front()->output.configUpdate = std::move(configUpdate);
        };
        finish(mPendingWorkQueue.front().first, fillWithConfig);
        mPendingWorkQueue.pop_front();
    }

#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: push idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(),
          work->input.ordinal.timestamp.peeku());
#endif
    mPendingWorkQueue.push_back(PendingWork(work->input.ordinal.frameIndex.peeku(),
                                            work->input.ordinal.timestamp.peeku()));
    std::sort(mPendingWorkQueue.begin(), mPendingWorkQueue.end(), comparePendingWork);
}

void C2FFMPEGVideoDecodeComponent::popPendingWork(const std::unique_ptr<C2Work>& work) {
    uint64_t index = work->input.ordinal.frameIndex.peeku();
    auto it = std::find_if(mPendingWorkQueue.begin(), mPendingWorkQueue.end(),
                           [index](const PendingWork& pw) { return index == pw.first; });
#if DEBUG_WORKQUEUE
    ALOGD("WorkQueue: pop idx=%" PRIu64 ", ts=%" PRIu64,
          work->input.ordinal.frameIndex.peeku(),
          work->input.ordinal.timestamp.peeku());
#endif
    if (it != mPendingWorkQueue.end()) mPendingWorkQueue.erase(it);
#if DEBUG_WORKQUEUE
    else ALOGD("WorkQueue: pop work not found idx=%" PRIu64, index);
#endif
    prunePendingWorksUntil(work);
}

void C2FFMPEGVideoDecodeComponent::prunePendingWorksUntil(
        const std::unique_ptr<C2Work>& work) {
    while (!mPendingWorkQueue.empty() &&
           mPendingWorkQueue.front().second < work->input.ordinal.timestamp.peeku()) {
        finish(mPendingWorkQueue.front().first, fillEmptyWork);
        mPendingWorkQueue.pop_front();
    }
}

/* -----------------------------------------------------------------------
 * SimpleC2Component lifecycle
 * --------------------------------------------------------------------- */

c2_status_t C2FFMPEGVideoDecodeComponent::onInit() {
    ALOGD("onInit");
    return initDecoder();
}

c2_status_t C2FFMPEGVideoDecodeComponent::onStop() {
    ALOGD("onStop");
    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::onReset() {
    ALOGD("onReset");
    deInitDecoder();
    initDecoder();
}

void C2FFMPEGVideoDecodeComponent::onRelease() {
    ALOGD("onRelease");
    deInitDecoder();
    if (mFFMPEGInitialized) {
        deInitFFmpeg();
        mFFMPEGInitialized = false;
    }
}

c2_status_t C2FFMPEGVideoDecodeComponent::onFlush_sm() {
    ALOGD("onFlush_sm");
    if (mCtx && avcodec_is_open(mCtx)) {
        avcodec_flush_buffers(mCtx);
        mEOSSignalled = false;
    }
    return C2_OK;
}

/* -----------------------------------------------------------------------
 * outputFrame / process / drain
 * --------------------------------------------------------------------- */

c2_status_t C2FFMPEGVideoDecodeComponent::outputFrame(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool) {
    c2_status_t err;
    std::vector<std::unique_ptr<C2Param>> configUpdate;

#if DEBUG_FRAMES
    ALOGD("outputFrame: pts=%" PRId64 " dts=%" PRId64 " ts=%" PRId64 " %dx%d (%x)",
          mFrame->pts, mFrame->pkt_dts, mFrame->best_effort_timestamp,
          mFrame->width, mFrame->height, mFrame->format);
#endif

    if (mFrame->width  != mIntf->getWidth() ||
        mFrame->height != mIntf->getHeight()) {
        ALOGD("outputFrame: video params changed - %d x %d (%x)",
              mFrame->width, mFrame->height, mFrame->format);

        C2StreamPictureSizeInfo::output size(0u, mFrame->width, mFrame->height);
        std::vector<std::unique_ptr<C2SettingResult>> failures;

        err = mIntf->config({ &size }, C2_MAY_BLOCK, &failures);
        if (err == OK) {
            configUpdate.push_back(C2Param::Copy(size));
            mCtx->width  = mFrame->width;
            mCtx->height = mFrame->height;
        } else {
            ALOGE("outputFrame: config update failed err = %d", err);
            return C2_CORRUPTED;
        }
    }

    std::shared_ptr<C2GraphicBlock> block;
    err = pool->fetchGraphicBlock(mFrame->width, mFrame->height,
                                  HAL_PIXEL_FORMAT_YCBCR_420_888,
                                  { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE },
                                  &block);
    if (err != C2_OK) {
        ALOGE("outputFrame: failed to fetch graphic block %dx%d err = %d",
              mFrame->width, mFrame->height, err);
        return C2_CORRUPTED;
    }

    C2GraphicView wView = block->map().get();
    err = wView.error();
    if (err != C2_OK) {
        ALOGE("outputFrame: graphic view map failed err = %d", err);
        return C2_CORRUPTED;
    }

    err = getOutputBuffer(&wView, block.get());
    if (err != C2_OK) return err;

    std::shared_ptr<C2Buffer> buffer =
        createGraphicBuffer(std::move(block), C2Rect(mFrame->width, mFrame->height));
    buffer->setInfo(mIntf->getPixelFormatInfo());

    if (work && c2_cntr64_t(mFrame->best_effort_timestamp) == work->input.ordinal.frameIndex) {
        prunePendingWorksUntil(work);
        work->worklets.front()->output.configUpdate = std::move(configUpdate);
        work->worklets.front()->output.buffers.clear();
        work->worklets.front()->output.buffers.push_back(buffer);
        work->worklets.front()->output.ordinal = work->input.ordinal;
        work->workletsProcessed = 1u;
        work->result = C2_OK;
    } else {
        auto fillWork = [buffer, &configUpdate, this](const std::unique_ptr<C2Work>& w) {
            popPendingWork(w);
            w->worklets.front()->output.configUpdate = std::move(configUpdate);
            w->worklets.front()->output.flags = (C2FrameData::flags_t)0;
            w->worklets.front()->output.buffers.clear();
            w->worklets.front()->output.buffers.push_back(buffer);
            w->worklets.front()->output.ordinal = w->input.ordinal;
            w->workletsProcessed = 1u;
            w->result = C2_OK;
#if DEBUG_FRAMES
            ALOGD("outputFrame: work(finish) idx=%" PRIu64 ", processed=%u, result=%d",
                  w->input.ordinal.frameIndex.peeku(), w->workletsProcessed, w->result);
#endif
        };
        finish(mFrame->best_effort_timestamp, fillWork);
    }

    return C2_OK;
}

void C2FFMPEGVideoDecodeComponent::process(
        const std::unique_ptr<C2Work>& work,
        const std::shared_ptr<C2BlockPool>& pool) {
    size_t inSize = 0u;
    bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM);
    C2ReadView rView = mDummyReadView;
    bool hasInputBuffer = false;

    if (!work->input.buffers.empty()) {
        rView         = work->input.buffers[0]->data().linearBlocks().front().map().get();
        inSize        = rView.capacity();
        hasInputBuffer = true;
    }

#if DEBUG_FRAMES
    ALOGD("process: input flags=%08x ts=%lu idx=%lu #buf=%lu[%lu] #conf=%lu #info=%lu",
          work->input.flags,
          work->input.ordinal.timestamp.peeku(),
          work->input.ordinal.frameIndex.peeku(),
          work->input.buffers.size(), inSize,
          work->input.configUpdate.size(),
          work->input.infoBuffers.size());
#endif

    if (mEOSSignalled) {
        ALOGE("process: ignoring work while EOS reached");
        work->workletsProcessed = 0u;
        work->result = C2_BAD_VALUE;
        return;
    }

    if (hasInputBuffer && rView.error()) {
        ALOGE("process: read view map failed err = %d", rView.error());
        work->workletsProcessed = 0u;
        work->result = rView.error();
        return;
    }

    work->result = C2_OK;
    work->worklets.front()->output.flags = (C2FrameData::flags_t)0;
    work->workletsProcessed = 0u;

    if (inSize || (eos && mCodecAlreadyOpened)) {
        c2_status_t err = C2_OK;

        if (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) {
            work->workletsProcessed = 1u;
            work->result = processCodecConfig(&rView);
            return;
        }

        if (!mCodecAlreadyOpened) {
            err = openDecoder();
            if (err != C2_OK) {
                work->workletsProcessed = 1u;
                work->result = err;
                return;
            }
        }

        bool inputConsumed   = false;
        bool outputAvailable = true;
        bool hasPicture      = false;
#if DEBUG_FRAMES
        int outputFrameCount = 0;
#endif

        while (!inputConsumed || outputAvailable) {
            if (!inputConsumed) {
                err = sendInputBuffer(&rView, work->input.ordinal.frameIndex.peekll());
                if (err == C2_OK) {
                    inputConsumed   = true;
                    outputAvailable = true;
                    work->input.buffers.clear();
                } else if (err != C2_BAD_STATE) {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }
            }

            if (outputAvailable) {
                hasPicture = false;
                err = receiveFrame(&hasPicture);
                if (err != C2_OK) {
                    work->workletsProcessed = 1u;
                    work->result = err;
                    return;
                }
                if (hasPicture) {
                    err = outputFrame(work, pool);
                    if (err != C2_OK) {
                        work->workletsProcessed = 1u;
                        work->result = err;
                        return;
                    }
#if DEBUG_FRAMES
                    else outputFrameCount++;
#endif
                } else {
#if DEBUG_FRAMES
                    if (!outputFrameCount) ALOGD("process: no frame");
#endif
                    outputAvailable = false;
                }
            }
        }
    }
#if DEBUG_FRAMES
    else ALOGD("process: empty work");
#endif

    if (eos) {
        mEOSSignalled = true;
        work->worklets.front()->output.flags = C2FrameData::FLAG_END_OF_STREAM;
        work->workletsProcessed = 1u;
    }

    if (work->workletsProcessed == 0u) {
        pushPendingWork(work);
    }

#if DEBUG_FRAMES
    ALOGD("process: work(end) idx=%" PRIu64 ", processed=%u, result=%d",
          work->input.ordinal.frameIndex.peeku(),
          work->workletsProcessed, work->result);
#endif
}

c2_status_t C2FFMPEGVideoDecodeComponent::drain(
        uint32_t drainMode,
        const std::shared_ptr<C2BlockPool>& pool) {
    ALOGD("drain: mode = %u", drainMode);

    if (drainMode == NO_DRAIN) {
        ALOGW("drain: NO_DRAIN is no-op");
        return C2_OK;
    }
    if (drainMode == DRAIN_CHAIN) {
        ALOGW("drain: DRAIN_CHAIN not supported");
        return C2_OMITTED;
    }
    if (!mCodecAlreadyOpened) {
        ALOGW("drain: codec not opened yet");
        return C2_OK;
    }

    bool hasPicture = false;
    c2_status_t err = C2_OK;

    err = sendInputBuffer(NULL, 0);
    while (err == C2_OK) {
        hasPicture = false;
        err = receiveFrame(&hasPicture);
        if (hasPicture) outputFrame(nullptr, pool);
        else            err = C2_NOT_FOUND;
    }
    return C2_OK;
}

} // namespace android
