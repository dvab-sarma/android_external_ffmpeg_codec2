/*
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

#ifndef FFMPEG_RGA_H
#define FFMPEG_RGA_H

#include <stddef.h>
#include <stdint.h>
#include "libavutil/hwcontext_drm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ffmpeg_rga_session ffmpeg_rga_session_t;

/*
 * Open and initialise the RGA V4L2 M2M device.
 * Returns NULL on failure; errbuf filled with a human-readable message.
 * One session per C2FFMPEGVideoDecodeComponent instance.
 */
ffmpeg_rga_session_t *ffmpeg_rga_session_create(char *errbuf, int errbuf_size);

/* Stop streaming, release V4L2 buffers, close fd. Safe with session==NULL. */
void ffmpeg_rga_session_destroy(ffmpeg_rga_session_t *session);

/*
 * Merge NV12M (two separate DMA-BUF fds) into a single contiguous NV12
 * DMA-BUF owned by the C2GraphicBlock, using RGA hardware.
 *
 *   src_drm_desc  — AVDRMFrameDescriptor* from mFrame->data[0].
 *                   objects[0].fd = Y-plane DMA-BUF  (rkvdec2 output)
 *                   objects[1].fd = UV-plane DMA-BUF (rkvdec2 output)
 *                   (If nb_objects==1 the buffer is already contiguous NV12;
 *                    we still run RGA to copy it into the gralloc buffer.)
 *
 *   dst_dmabuf_fd — Single DMA-BUF fd from the C2GraphicBlock
 *                   (native_handle_t->data[0] for minigbm_gbm_mesa).
 *                   Layout: Y plane at offset 0, UV plane at offset
 *                   dst_y_stride * height.
 *
 *   width/height  — Frame dimensions in pixels.
 *   dst_y_stride  — Byte stride of the Y plane in the destination buffer
 *                   (from C2PlanarLayout::planes[PLANE_Y].rowInc).
 *
 * Returns 0 on success, -1 on failure (errbuf filled).
 */
int ffmpeg_rga_session_convert_nv12m_to_nv12(
        ffmpeg_rga_session_t       *session,
        const AVDRMFrameDescriptor *src_drm_desc,
        int                         dst_dmabuf_fd,
        int                         width,
        int                         height,
        int                         dst_y_stride,
        char                       *errbuf,
        int                         errbuf_size);

/*
 * Convert a 10-bit NV15 rkvdec2 CAPTURE buffer to 8-bit NV12 gralloc buffer
 * using RGA hardware (sw_src_yuv10_e path, zero CPU involvement).
 *
 *   src_drm_desc  — AVDRMFrameDescriptor* from mFrame->data[0].
 *                   nb_objects == 1 (NV15 is always a single DMA-BUF).
 *                   layers[0].format == DRM_FORMAT_NV15.
 *                   planes[0].pitch  == Y stride (= width * 5/4).
 *                   planes[1].offset == UV byte offset (= Y_stride * aligned_height).
 *
 *   dst_dmabuf_fd — Single NV12 DMA-BUF fd from the C2GraphicBlock.
 *
 *   width/height  — Real frame dimensions in pixels.
 *   dst_y_stride  — Byte stride of Y plane in destination (currently unused,
 *                   kept for API symmetry with convert_nv12m_to_nv12).
 *
 * Returns 0 on success, -1 on failure (errbuf filled).
 */
int ffmpeg_rga_session_convert_nv15_to_nv12(
        ffmpeg_rga_session_t       *session,
        const AVDRMFrameDescriptor *src_drm_desc,
        int                         dst_dmabuf_fd,
        int                         width,
        int                         height,
        int                         dst_y_stride,
        char                       *errbuf,
        int                         errbuf_size);

#ifdef __cplusplus
}
#endif

#endif /* FFMPEG_RGA_H */
