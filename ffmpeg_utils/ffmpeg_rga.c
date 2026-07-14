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


#define LOG_TAG "ffmpeg_rga"
#include <cutils/log.h>

#include "ffmpeg_rga.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <linux/videodev2.h>

#ifndef V4L2_PIX_FMT_NV15
#define V4L2_PIX_FMT_NV15 v4l2_fourcc('N', 'V', '1', '5')
#endif

/* -------------------------------------------------------------------------
 * Constants
 * ---------------------------------------------------------------------- */

#define RGA_DEV_PROBE_MAX    32
#define RGA_POLL_TIMEOUT_MS  500
#define RGA_PAGE_SIZE        4096u

/* -------------------------------------------------------------------------
 * Session state
 * ---------------------------------------------------------------------- */

struct ffmpeg_rga_session {
    int      fd;
    int      cfg_width;
    int      cfg_height;
    int      cfg_nb_objects;     /* 1 = single DMA-BUF (NV12), 2 = separate fds (NV12M) */
    uint32_t cfg_uv_offset;      /* nb_objects==1: UV byte offset within shared DMA-BUF */
    size_t   cfg_src_y_size;
    size_t   cfg_src_uv_size;
    uint32_t cfg_out_sizeimage[2]; /* sizeimage per OUTPUT plane from S_FMT */
    uint32_t cfg_cap_sizeimage;    /* sizeimage for CAPTURE plane from S_FMT */
    int      streaming;
    int      has_internal_iommu; /* 1=RGA2 (needs height padding + S_SELECTION); 0=RGA3 */
};

/* -------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------- */

static void rga_err(char *eb, int esz, const char *fmt, ...) {
    if (!eb || esz <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(eb, esz, fmt, ap);
    va_end(ap);
    ALOGE("ffmpeg_rga: %s", eb);
}

static int rga_ioctl(int fd, unsigned long req, void *arg,
                     const char *name, char *eb, int esz) {
    int r = ioctl(fd, req, arg);
    if (r < 0)
        rga_err(eb, esz, "%s: %s (%d)", name, strerror(errno), errno);
    return r;
}
#define RGA_IOC(fd, req, arg, eb, esz) \
    rga_ioctl((fd), (req), (arg), #req, (eb), (esz))

/* -------------------------------------------------------------------------
 * Device probe
 * ---------------------------------------------------------------------- */

static int rga_open_device(char *eb, int esz) {
    int rga2_fd = -1, rga3_fd = -1;
    char rga2_path[32] = {}, rga3_path[32] = {};

    {
        int fd = open("/dev/video-rga", O_RDWR | O_CLOEXEC);
        if (fd >= 0) { ALOGI("ffmpeg_rga: opened /dev/video-rga"); return fd; }
    }
    for (int i = 0; i < RGA_DEV_PROBE_MAX; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        struct v4l2_capability cap = {};
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) { close(fd); continue; }

        int is_rga = (strstr((const char *)cap.driver, "rga") ||
                      strstr((const char *)cap.card,   "rga") ||
                      strstr((const char *)cap.driver, "RGA") ||
                      strstr((const char *)cap.card,   "RGA"));
        int has_m2m = (cap.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) &&
                      (cap.capabilities & V4L2_CAP_STREAMING);
        if (!is_rga || !has_m2m) { close(fd); continue; }

        /* Prefer RGA3 (system IOMMU, native DMA) over RGA2 (internal MMU) */
        if (strstr((const char *)cap.card, "rga3") && rga3_fd < 0) {
            rga3_fd = fd;
            snprintf(rga3_path, sizeof(rga3_path), "%s", path);
            ALOGI("ffmpeg_rga: found RGA3 at %s card=%s", path, cap.card);
        } else if (rga2_fd < 0) {
            rga2_fd = fd;
            snprintf(rga2_path, sizeof(rga2_path), "%s", path);
            ALOGI("ffmpeg_rga: found RGA2 at %s card=%s", path, cap.card);
        } else {
            close(fd);
        }
    }

    if (rga3_fd >= 0) {
        if (rga2_fd >= 0) close(rga2_fd);
        ALOGI("ffmpeg_rga: using RGA3 at %s", rga3_path);
        return rga3_fd;
    }
    if (rga2_fd >= 0) {
        ALOGI("ffmpeg_rga: using RGA2 at %s", rga2_path);
        return rga2_fd;
    }
    rga_err(eb, esz, "no RGA V4L2 M2M MPLANE device found");
    return -1;
}

/* -------------------------------------------------------------------------
 * Stream control
 * ---------------------------------------------------------------------- */

static int rga_streamon(struct ffmpeg_rga_session *s, char *eb, int esz) {
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (RGA_IOC(s->fd, VIDIOC_STREAMON, &t, eb, esz) < 0) return -1;
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (RGA_IOC(s->fd, VIDIOC_STREAMON, &t, eb, esz) < 0) return -1;
    s->streaming = 1;
    return 0;
}

static void rga_streamoff(struct ffmpeg_rga_session *s) {
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ioctl(s->fd, VIDIOC_STREAMOFF, &t);
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    ioctl(s->fd, VIDIOC_STREAMOFF, &t);
    s->streaming = 0;
}

/* -------------------------------------------------------------------------
 * Format + buffer slot allocation
 *
 * Two modes depending on nb_objects:
 *
 *  nb_objects >= 2 (NV12M, separate DMA-BUF fds for Y and UV):
 *   OUTPUT: V4L2_PIX_FMT_NV12M, 2 planes, height padded so that
 *     n_desc >= ceil(Y_fd_size/PAGE) + ceil(UV_fd_size/PAGE).
 *   The kernel's fill_descriptors() (patched) stops silently when the table
 *   is full; extra DMA-BUF padding pages are not mapped.
 *
 *  nb_objects == 1 (contiguous NV12 in one DMA-BUF):
 *   OUTPUT: V4L2_PIX_FMT_NV12, 1 plane.
 *   height_nv12 = uv_data_offset / width — so that the kernel driver's
 *   get_plane_offset(f,1) = width*height_nv12 equals the actual UV byte
 *   offset.  The patched fill_descriptors() stops silently when the
 *   descriptor table (sized for the NV12 content) is full; padding pages
 *   at the end of the DMA-BUF are silently skipped.
 * ---------------------------------------------------------------------- */

static int rga_configure(struct ffmpeg_rga_session *s,
                         int      width,
                         int      height,
                         int      nb_objects,
                         size_t   src_y_buf_size,
                         size_t   src_uv_buf_size,
                         uint32_t uv_data_offset,
                         char    *eb,
                         int      esz)
{
    if (nb_objects >= 2) {
        /*
         * NV12M path: two separate DMA-BUF fds.
         *
         * RGA2 (has_internal_iommu): pad OUTPUT height so the MMU descriptor
         * table (sized from sizeimage sum) covers all pages of both DMA-BUFs.
         * S_SELECTION CROP is then used to limit hw processing to real height.
         *
         * RGA3 (!has_internal_iommu): uses vb2_dma_contig; each plane's
         * DMA address is fetched directly — no descriptor table, no padding.
         */
        int height_fmt;
        if (s->has_internal_iommu) {
            size_t y_pages  = (src_y_buf_size  + RGA_PAGE_SIZE - 1) / RGA_PAGE_SIZE;
            size_t uv_pages = (src_uv_buf_size + RGA_PAGE_SIZE - 1) / RGA_PAGE_SIZE;
            size_t total    = y_pages + uv_pages;
            size_t num      = total * RGA_PAGE_SIZE * 2;
            size_t denom    = (size_t)width * 3;
            height_fmt      = (int)((num + denom - 1) / denom);
            height_fmt      = (height_fmt + 1) & ~1;
            if (height_fmt < height) height_fmt = height;
            ALOGD("ffmpeg_rga: NV12M RGA2 %dx%d height_fmt=%d y_pages=%zu uv_pages=%zu",
                  width, height, height_fmt, y_pages, uv_pages);
        } else {
            height_fmt = height;
            ALOGD("ffmpeg_rga: NV12M RGA3 %dx%d (direct DMA, no padding)", width, height);
        }

        struct v4l2_format fmt = {};
        fmt.type                   = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        fmt.fmt.pix_mp.width       = (uint32_t)width;
        fmt.fmt.pix_mp.height      = (uint32_t)height_fmt;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
        fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes  = 2;
        if (RGA_IOC(s->fd, VIDIOC_S_FMT, &fmt, eb, esz) < 0) return -1;
        s->cfg_out_sizeimage[0] = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        s->cfg_out_sizeimage[1] = fmt.fmt.pix_mp.plane_fmt[1].sizeimage;
        ALOGD("ffmpeg_rga: OUTPUT NV12M %dx%d (padded from %d) planes=%d stride=%u",
              fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height, height,
              fmt.fmt.pix_mp.num_planes,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline);
    } else {
        /*
         * nb_objects==1: single DMA-BUF containing NV12 data.
         *
         * Set height_nv12 = uv_data_offset / width so the kernel driver's
         * get_plane_offset(f,1) = stride * height_nv12 = uv_data_offset.
         * This applies to both RGA2 and RGA3.  On RGA3 (no S_SELECTION),
         * the result is a minor downscale from aligned_height to real_height
         * (e.g. 8px at 1080p = 0.7%) which is imperceptible; wrong UV
         * addressing produces a full green bar — far worse.
         */
        int height_nv12 = (uv_data_offset > 0)
                          ? (int)(uv_data_offset / (uint32_t)width)
                          : height;
        if (height_nv12 < height) height_nv12 = height;
        if (!s->has_internal_iommu && height_nv12 > height)
            ALOGD("ffmpeg_rga: RGA3 NV12 1-plane: scaling %d→%d rows (codec alignment)",
                  height_nv12, height);

        ALOGD("ffmpeg_rga: configure NV12(1-plane) %dx%d height_nv12=%d "
              "uv_offset=%u", width, height, height_nv12, uv_data_offset);

        struct v4l2_format fmt = {};
        fmt.type                   = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        fmt.fmt.pix_mp.width       = (uint32_t)width;
        fmt.fmt.pix_mp.height      = (uint32_t)height_nv12;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes  = 1;
        if (RGA_IOC(s->fd, VIDIOC_S_FMT, &fmt, eb, esz) < 0) return -1;
        s->cfg_out_sizeimage[0] = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        s->cfg_out_sizeimage[1] = 0;
        ALOGD("ffmpeg_rga: OUTPUT NV12 %dx%d (1-plane) stride=%u sizeimage=%u",
              fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline,
              fmt.fmt.pix_mp.plane_fmt[0].sizeimage);
    }

    /* Restrict OUTPUT processing to real frame dimensions (RGA2 only; RGA3 lacks SELECTION) */
    if (s->has_internal_iommu) {
        struct v4l2_selection sel = {};
        sel.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        sel.target   = V4L2_SEL_TGT_CROP;
        sel.r.left   = 0;
        sel.r.top    = 0;
        sel.r.width  = (uint32_t)width;
        sel.r.height = (uint32_t)height;
        if (RGA_IOC(s->fd, VIDIOC_S_SELECTION, &sel, eb, esz) < 0) return -1;
    }

    /* CAPTURE: NV12, actual frame height */
    {
        struct v4l2_format fmt = {};
        fmt.type                   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        fmt.fmt.pix_mp.width       = (uint32_t)width;
        fmt.fmt.pix_mp.height      = (uint32_t)height;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes  = 1;
        if (RGA_IOC(s->fd, VIDIOC_S_FMT, &fmt, eb, esz) < 0) return -1;
        s->cfg_cap_sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        ALOGD("ffmpeg_rga: CAPTURE NV12 %dx%d stride=%u sizeimage=%u",
              fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline,
              fmt.fmt.pix_mp.plane_fmt[0].sizeimage);
    }

    if (s->has_internal_iommu) {
        struct v4l2_selection sel = {};
        sel.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        sel.target   = V4L2_SEL_TGT_COMPOSE;
        sel.r.left   = 0;
        sel.r.top    = 0;
        sel.r.width  = (uint32_t)width;
        sel.r.height = (uint32_t)height;
        if (RGA_IOC(s->fd, VIDIOC_S_SELECTION, &sel, eb, esz) < 0) return -1;
    }

    /* REQBUFS: 1 buffer slot per queue; fds supplied per-frame at QBUF */
    {
        struct v4l2_requestbuffers rb = {};
        rb.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        rb.memory = V4L2_MEMORY_DMABUF;
        rb.count  = 1;
        if (RGA_IOC(s->fd, VIDIOC_REQBUFS, &rb, eb, esz) < 0) return -1;
    }
    {
        struct v4l2_requestbuffers rb = {};
        rb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        rb.memory = V4L2_MEMORY_DMABUF;
        rb.count  = 1;
        if (RGA_IOC(s->fd, VIDIOC_REQBUFS, &rb, eb, esz) < 0) return -1;
    }

    s->cfg_width       = width;
    s->cfg_height      = height;
    s->cfg_nb_objects  = nb_objects;
    s->cfg_uv_offset   = uv_data_offset;
    s->cfg_src_y_size  = src_y_buf_size;
    s->cfg_src_uv_size = src_uv_buf_size;
    return 0;
}

static void rga_release_bufs(struct ffmpeg_rga_session *s) {
    struct v4l2_requestbuffers rb = {};
    rb.memory = V4L2_MEMORY_DMABUF;
    rb.count  = 0;
    rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ioctl(s->fd, VIDIOC_REQBUFS, &rb);
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    ioctl(s->fd, VIDIOC_REQBUFS, &rb);
}

/* -------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------- */

ffmpeg_rga_session_t *ffmpeg_rga_session_create(char *errbuf, int errbuf_size) {
    struct ffmpeg_rga_session *s = calloc(1, sizeof(*s));
    if (!s) { rga_err(errbuf, errbuf_size, "OOM"); return NULL; }
    s->fd = -1;
    s->fd = rga_open_device(errbuf, errbuf_size);
    if (s->fd < 0) { free(s); return NULL; }

    /* Detect RGA2 vs RGA3: RGA3 uses system IOMMU, needs no height padding or S_SELECTION */
    {
        struct v4l2_capability cap = {};
        if (ioctl(s->fd, VIDIOC_QUERYCAP, &cap) == 0) {
            s->has_internal_iommu = (strstr((const char *)cap.card, "rga3") == NULL);
        } else {
            s->has_internal_iommu = 1; /* assume RGA2 on error */
        }
        ALOGI("ffmpeg_rga: session created fd=%d has_internal_iommu=%d",
              s->fd, s->has_internal_iommu);
    }
    return s;
}

void ffmpeg_rga_session_destroy(ffmpeg_rga_session_t *session) {
    if (!session) return;
    if (session->streaming) rga_streamoff(session);
    if (session->fd >= 0) {
        rga_release_bufs(session);
        close(session->fd);
    }
    ALOGI("ffmpeg_rga: session destroyed");
    free(session);
}

int ffmpeg_rga_session_convert_nv12m_to_nv12(
        ffmpeg_rga_session_t       *session,
        const AVDRMFrameDescriptor *src_drm_desc,
        int                         dst_dmabuf_fd,
        int                         width,
        int                         height,
        int                         dst_y_stride,
        char                       *errbuf,
        int                         errbuf_size)
{
    char eb[256] = {};

    if (!session || session->fd < 0) {
        rga_err(errbuf, errbuf_size, "invalid session"); return -1;
    }
    if (!src_drm_desc || src_drm_desc->nb_objects < 1) {
        rga_err(errbuf, errbuf_size, "bad AVDRMFrameDescriptor"); return -1;
    }
    if (dst_dmabuf_fd < 0) {
        rga_err(errbuf, errbuf_size, "bad dst_dmabuf_fd"); return -1;
    }

    /* Log DRM descriptor once per configure (when session not yet streaming) */
    if (!session->streaming) {
        ALOGD("ffmpeg_rga: drm nb_objects=%d nb_layers=%d",
              src_drm_desc->nb_objects, src_drm_desc->nb_layers);
        for (int i = 0; i < src_drm_desc->nb_objects; i++)
            ALOGD("ffmpeg_rga:   objects[%d] fd=%d size=%zu",
                  i, src_drm_desc->objects[i].fd,
                  (size_t)src_drm_desc->objects[i].size);
        if (src_drm_desc->nb_layers > 0) {
            const AVDRMLayerDescriptor *lay = &src_drm_desc->layers[0];
            ALOGD("ffmpeg_rga:   layer[0] fmt=0x%08x nb_planes=%d",
                  lay->format, lay->nb_planes);
            for (int i = 0; i < lay->nb_planes; i++)
                ALOGD("ffmpeg_rga:     plane[%d] obj=%d offset=%td pitch=%td",
                      i, lay->planes[i].object_index,
                      lay->planes[i].offset, lay->planes[i].pitch);
        }
    }

    int nb_objects = src_drm_desc->nb_objects;

    int    y_fd       = src_drm_desc->objects[0].fd;
    size_t y_buf_size = (size_t)src_drm_desc->objects[0].size;
    if (y_buf_size == 0) y_buf_size = (size_t)width * height;

    int    uv_fd;
    size_t uv_buf_size;
    uint32_t uv_data_offset;

    if (nb_objects >= 2) {
        uv_fd          = src_drm_desc->objects[1].fd;
        uv_buf_size    = (size_t)src_drm_desc->objects[1].size;
        uv_data_offset = 0;
        if (uv_buf_size == 0) uv_buf_size = (size_t)width * height / 2;
    } else {
        /*
         * nb_objects==1: Y and UV are in one DMA-BUF.
         * Use NV12 (1-plane) on the OUTPUT queue.
         * uv_data_offset comes from the DRM layer descriptor.
         */
        uv_fd = src_drm_desc->objects[0].fd;
        if (src_drm_desc->nb_layers > 0 &&
            src_drm_desc->layers[0].nb_planes >= 2)
            uv_data_offset = (uint32_t)src_drm_desc->layers[0].planes[1].offset;
        else
            uv_data_offset = (uint32_t)(width * height);
        /* uv_buf_size is unused for NV12 1-plane mode; pass a nominal value */
        uv_buf_size = y_buf_size / 2;
    }

    /*
     * Reconfigure if anything that affects the format changed.
     */
    if (session->cfg_width       != width          ||
        session->cfg_height      != height         ||
        session->cfg_nb_objects  != nb_objects     ||
        session->cfg_uv_offset   != uv_data_offset ||
        session->cfg_src_y_size  != y_buf_size     ||
        session->cfg_src_uv_size != uv_buf_size    ||
        !session->streaming) {
        if (session->streaming) {
            ALOGD("ffmpeg_rga: reconfigure %dx%d nb_obj=%d -> %dx%d nb_obj=%d",
                  session->cfg_width, session->cfg_height, session->cfg_nb_objects,
                  width, height, nb_objects);
            rga_streamoff(session);
            rga_release_bufs(session);
        }
        if (rga_configure(session, width, height, nb_objects,
                          y_buf_size, uv_buf_size, uv_data_offset,
                          eb, sizeof(eb)) < 0)
            goto fail;
        if (rga_streamon(session, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* ---------------------------------------------------------------
     * QBUF OUTPUT
     * nb_objects >= 2: NV12M — two planes, separate fds
     * nb_objects == 1: NV12  — one plane, single fd
     * length=0 → vb2 uses DMA-BUF's own size (avoids min_length check
     *            failing when DMA-BUF has codec-alignment padding)
     * ------------------------------------------------------------- */
    if (nb_objects >= 2) {
        struct v4l2_plane planes[2] = {};
        planes[0].m.fd        = y_fd;
        planes[0].bytesused   = 0;
        planes[0].length      = 0;
        planes[0].data_offset = 0;
        planes[1].m.fd        = uv_fd;
        planes[1].bytesused   = 0;
        planes[1].length      = 0;
        planes[1].data_offset = 0;

        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 2;
        buf.m.planes = planes;
        buf.field    = V4L2_FIELD_NONE;
        if (RGA_IOC(session->fd, VIDIOC_QBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    } else {
        struct v4l2_plane plane[1] = {};
        plane[0].m.fd        = y_fd;
        plane[0].bytesused   = 0;
        plane[0].length      = 0;
        plane[0].data_offset = 0;

        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        buf.field    = V4L2_FIELD_NONE;
        if (RGA_IOC(session->fd, VIDIOC_QBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* ---------------------------------------------------------------
     * QBUF CAPTURE — destination NV12: single contiguous DMA-BUF
     * ------------------------------------------------------------- */
    {
        struct v4l2_plane plane[1] = {};
        plane[0].m.fd        = dst_dmabuf_fd;
        plane[0].bytesused   = 0;
        plane[0].length      = 0;
        plane[0].data_offset = 0;

        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        buf.field    = V4L2_FIELD_NONE;
        if (RGA_IOC(session->fd, VIDIOC_QBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* ---------------------------------------------------------------
     * Wait for CAPTURE buffer to be filled by RGA hardware.
     * POLLIN signals CAPTURE queue has a completed buffer.
     * ------------------------------------------------------------- */
    {
        struct pollfd pfd = { .fd = session->fd, .events = POLLIN };
        int r = poll(&pfd, 1, RGA_POLL_TIMEOUT_MS);
        if (r < 0) {
            rga_err(eb, sizeof(eb), "poll: %s", strerror(errno));
            goto fail;
        }
        if (r == 0) {
            rga_err(eb, sizeof(eb), "poll timeout after %d ms",
                    RGA_POLL_TIMEOUT_MS);
            goto fail;
        }
    }

    /* ---------------------------------------------------------------
     * DQBUF CAPTURE
     * ------------------------------------------------------------- */
    {
        struct v4l2_plane plane[1] = {};
        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        if (RGA_IOC(session->fd, VIDIOC_DQBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
        if (buf.flags & V4L2_BUF_FLAG_ERROR) {
            rga_err(eb, sizeof(eb), "DQBUF CAPTURE: V4L2_BUF_FLAG_ERROR");
            goto fail;
        }
    }

    /* ---------------------------------------------------------------
     * DQBUF OUTPUT
     * ------------------------------------------------------------- */
    {
        int num_planes = (nb_objects >= 2) ? 2 : 1;
        struct v4l2_plane planes[2] = {};
        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = (uint32_t)num_planes;
        buf.m.planes = planes;
        if (RGA_IOC(session->fd, VIDIOC_DQBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    return 0;

fail:
    if (errbuf && errbuf_size > 0 && eb[0])
        snprintf(errbuf, errbuf_size, "%s", eb);
    return -1;
}

/* -------------------------------------------------------------------------
 * NV15 → NV12 path (10-bit rkvdec2 → 8-bit gralloc)
 *
 * RGA3 uses hw_format=RGA3_COLOR_FMT_YUV420_10B + WIN_YUV10B_COMPACT bit.
 * The kernel driver's get_plane_offset(f, info, 1) = plane_fmt[0].bytesperline
 * * height_fmt.  Setting height_fmt = aligned_height makes the UV base
 * address = Y_stride * aligned_height, which matches the rkvdec2 DMA-BUF
 * layout (Y plane then UV plane, both using NV15 compact stride).
 *
 * RGA3 lacks S_SELECTION (features=0), so we skip it and accept the minor
 * downscale from aligned_height → real_height (codec alignment pixels only,
 * e.g. 8px at 1080p = 0.7%) — identical to the NV12 1-plane approach.
 *
 * RGA2 (has_internal_iommu): uses S_SELECTION CROP to restrict processing
 * to the real frame after setting padded height for the MMU descriptor table.
 * ---------------------------------------------------------------------- */

static int rga_configure_nv15(struct ffmpeg_rga_session *s,
                               int width,
                               int height,         /* real frame height */
                               int aligned_height, /* codec-aligned buffer height */
                               char *eb, int esz)
{
    /*
     * OUTPUT: NV15, aligned_height rows.
     * UV offset = plane_fmt[0].bytesperline * aligned_height = actual UV start
     * in the rkvdec2 DMA-BUF.  On RGA3 this also sets the scale source height;
     * the minor aligned_height→height downscale is invisible.
     */
    {
        struct v4l2_format fmt = {};
        fmt.type                   = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        fmt.fmt.pix_mp.width       = (uint32_t)width;
        fmt.fmt.pix_mp.height      = (uint32_t)aligned_height;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV15;
        fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes  = 1;
        if (RGA_IOC(s->fd, VIDIOC_S_FMT, &fmt, eb, esz) < 0) return -1;
        s->cfg_out_sizeimage[0] = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        s->cfg_out_sizeimage[1] = 0;
        ALOGD("ffmpeg_rga: NV15 OUTPUT %dx%d (aligned_h=%d) stride=%u sizeimage=%u",
              fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height, aligned_height,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline,
              fmt.fmt.pix_mp.plane_fmt[0].sizeimage);
    }

    /* CROP: restrict to real frame (RGA2 only; RGA3 skips — no S_SELECTION support) */
    if (s->has_internal_iommu) {
        struct v4l2_selection sel = {};
        sel.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        sel.target   = V4L2_SEL_TGT_CROP;
        sel.r.left   = 0;
        sel.r.top    = 0;
        sel.r.width  = (uint32_t)width;
        sel.r.height = (uint32_t)height;
        if (RGA_IOC(s->fd, VIDIOC_S_SELECTION, &sel, eb, esz) < 0) return -1;
    } else if (aligned_height > height) {
        ALOGD("ffmpeg_rga: NV15 RGA3 %dx%d: scaling %d→%d rows (codec alignment)",
              width, height, aligned_height, height);
    }

    /* CAPTURE: standard NV12, real dimensions */
    {
        struct v4l2_format fmt = {};
        fmt.type                   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        fmt.fmt.pix_mp.width       = (uint32_t)width;
        fmt.fmt.pix_mp.height      = (uint32_t)height;
        fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
        fmt.fmt.pix_mp.field       = V4L2_FIELD_NONE;
        fmt.fmt.pix_mp.num_planes  = 1;
        if (RGA_IOC(s->fd, VIDIOC_S_FMT, &fmt, eb, esz) < 0) return -1;
        s->cfg_cap_sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
        ALOGD("ffmpeg_rga: NV15 CAPTURE NV12 %dx%d stride=%u sizeimage=%u",
              fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
              fmt.fmt.pix_mp.plane_fmt[0].bytesperline,
              fmt.fmt.pix_mp.plane_fmt[0].sizeimage);
    }

    if (s->has_internal_iommu) {
        struct v4l2_selection sel = {};
        sel.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        sel.target   = V4L2_SEL_TGT_COMPOSE;
        sel.r.left   = 0;
        sel.r.top    = 0;
        sel.r.width  = (uint32_t)width;
        sel.r.height = (uint32_t)height;
        if (RGA_IOC(s->fd, VIDIOC_S_SELECTION, &sel, eb, esz) < 0) return -1;
    }

    {
        struct v4l2_requestbuffers rb = {};
        rb.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        rb.memory = V4L2_MEMORY_DMABUF;
        rb.count  = 1;
        if (RGA_IOC(s->fd, VIDIOC_REQBUFS, &rb, eb, esz) < 0) return -1;
    }
    {
        struct v4l2_requestbuffers rb = {};
        rb.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        rb.memory = V4L2_MEMORY_DMABUF;
        rb.count  = 1;
        if (RGA_IOC(s->fd, VIDIOC_REQBUFS, &rb, eb, esz) < 0) return -1;
    }

    s->cfg_width      = width;
    s->cfg_height     = height;
    s->cfg_nb_objects = 0; /* sentinel: NV15 mode (distinct from nb_objects==1 NV12) */
    /* store UV offset so reconfigure can detect aligned_height change */
    s->cfg_uv_offset  = (uint32_t)((uint32_t)width * 5u / 4u * (uint32_t)aligned_height);
    s->cfg_src_y_size  = 0;
    s->cfg_src_uv_size = 0;
    return 0;
}

int ffmpeg_rga_session_convert_nv15_to_nv12(
        ffmpeg_rga_session_t       *session,
        const AVDRMFrameDescriptor *src_drm_desc,
        int                         dst_dmabuf_fd,
        int                         width,
        int                         height,
        int                         dst_y_stride,
        char                       *errbuf,
        int                         errbuf_size)
{
    (void)dst_y_stride;
    char eb[256] = {};

    if (!session || session->fd < 0) {
        rga_err(errbuf, errbuf_size, "invalid session"); return -1;
    }
    if (!src_drm_desc || src_drm_desc->nb_objects < 1) {
        rga_err(errbuf, errbuf_size, "bad AVDRMFrameDescriptor"); return -1;
    }
    if (dst_dmabuf_fd < 0) {
        rga_err(errbuf, errbuf_size, "bad dst_dmabuf_fd"); return -1;
    }

    int src_fd = src_drm_desc->objects[0].fd;

    /*
     * Derive aligned_height from the DRM descriptor:
     *   planes[1].offset = Y_stride * aligned_height
     *   Y_stride         = planes[0].pitch (= width * 5/4 for NV15)
     */
    int aligned_height = height;
    if (src_drm_desc->nb_layers > 0 &&
        src_drm_desc->layers[0].nb_planes >= 2) {
        ptrdiff_t uv_off  = src_drm_desc->layers[0].planes[1].offset;
        ptrdiff_t y_pitch = src_drm_desc->layers[0].planes[0].pitch;
        if (y_pitch > 0)
            aligned_height = (int)(uv_off / y_pitch);
    }
    if (aligned_height < height) aligned_height = height;

    uint32_t uv_offset = (uint32_t)((uint32_t)width * 5u / 4u * (uint32_t)aligned_height);

    if (!session->streaming) {
        ALOGD("ffmpeg_rga: NV15 drm nb_objects=%d nb_layers=%d",
              src_drm_desc->nb_objects, src_drm_desc->nb_layers);
        for (int i = 0; i < src_drm_desc->nb_objects; i++)
            ALOGD("ffmpeg_rga:   objects[%d] fd=%d size=%zu",
                  i, src_drm_desc->objects[i].fd,
                  (size_t)src_drm_desc->objects[i].size);
        if (src_drm_desc->nb_layers > 0) {
            const AVDRMLayerDescriptor *lay = &src_drm_desc->layers[0];
            ALOGD("ffmpeg_rga:   layer[0] fmt=0x%08x nb_planes=%d",
                  lay->format, lay->nb_planes);
            for (int i = 0; i < lay->nb_planes; i++)
                ALOGD("ffmpeg_rga:     plane[%d] obj=%d offset=%td pitch=%td",
                      i, lay->planes[i].object_index,
                      lay->planes[i].offset, lay->planes[i].pitch);
        }
        ALOGD("ffmpeg_rga: NV15 aligned_height=%d uv_offset=%u",
              aligned_height, uv_offset);
    }

    if (session->cfg_width      != width      ||
        session->cfg_height     != height     ||
        session->cfg_nb_objects != 0          ||
        session->cfg_uv_offset  != uv_offset  ||
        !session->streaming) {
        if (session->streaming) {
            ALOGD("ffmpeg_rga: NV15 reconfigure %dx%d -> %dx%d aligned_h=%d",
                  session->cfg_width, session->cfg_height,
                  width, height, aligned_height);
            rga_streamoff(session);
            rga_release_bufs(session);
        }
        if (rga_configure_nv15(session, width, height, aligned_height,
                               eb, sizeof(eb)) < 0)
            goto fail;
        if (rga_streamon(session, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* QBUF OUTPUT: single NV15 DMA-BUF (Y + UV packed in one fd) */
    {
        struct v4l2_plane plane[1] = {};
        plane[0].m.fd        = src_fd;
        plane[0].bytesused   = 0;
        plane[0].length      = 0;
        plane[0].data_offset = 0;

        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        buf.field    = V4L2_FIELD_NONE;
        if (RGA_IOC(session->fd, VIDIOC_QBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* QBUF CAPTURE: NV12 destination DMA-BUF */
    {
        struct v4l2_plane plane[1] = {};
        plane[0].m.fd        = dst_dmabuf_fd;
        plane[0].bytesused   = 0;
        plane[0].length      = 0;
        plane[0].data_offset = 0;

        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        buf.field    = V4L2_FIELD_NONE;
        if (RGA_IOC(session->fd, VIDIOC_QBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    /* Wait for RGA to complete (CAPTURE queue signals POLLIN) */
    {
        struct pollfd pfd = { .fd = session->fd, .events = POLLIN };
        int r = poll(&pfd, 1, RGA_POLL_TIMEOUT_MS);
        if (r < 0) {
            rga_err(eb, sizeof(eb), "poll: %s", strerror(errno));
            goto fail;
        }
        if (r == 0) {
            rga_err(eb, sizeof(eb), "poll timeout after %d ms",
                    RGA_POLL_TIMEOUT_MS);
            goto fail;
        }
    }

    /* DQBUF CAPTURE */
    {
        struct v4l2_plane plane[1] = {};
        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        if (RGA_IOC(session->fd, VIDIOC_DQBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
        if (buf.flags & V4L2_BUF_FLAG_ERROR) {
            rga_err(eb, sizeof(eb), "DQBUF CAPTURE: V4L2_BUF_FLAG_ERROR");
            goto fail;
        }
    }

    /* DQBUF OUTPUT */
    {
        struct v4l2_plane plane[1] = {};
        struct v4l2_buffer buf = {};
        buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory   = V4L2_MEMORY_DMABUF;
        buf.index    = 0;
        buf.length   = 1;
        buf.m.planes = plane;
        if (RGA_IOC(session->fd, VIDIOC_DQBUF, &buf, eb, sizeof(eb)) < 0)
            goto fail;
    }

    return 0;

fail:
    if (errbuf && errbuf_size > 0 && eb[0])
        snprintf(errbuf, errbuf_size, "%s", eb);
    return -1;
}
