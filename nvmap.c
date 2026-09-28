/*
 * Copyright 2018 The Chromium OS Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifdef DRV_NVMAP

#include <assert.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "external/nvmap.h"
#include "external/nv_drm_common_ioctl.h"
#include "tegra_drm.h"
#include "drv_helpers.h"
#include "drv_priv.h"
#include "util.h"

#define NV_GOB_HEIGHT_KIND_FERMI 0
#define NV_GOB_HEIGHT_KIND_G80 1
#define NV_GOB_HEIGHT_KIND_TURING 2

#define NV_GOB_SECTOR_LAYOUT_TEGRA 0
#define NV_GOB_SECTOR_LAYOUT_FERMI 1
#define NV_GOB_SECTOR_LAYOUT_BLACKWELL_8 2
#define NV_GOB_SECTOR_LAYOUT_BLACKWELL_16 3

#define NV_MMU_PTE_KIND_GENERIC_MEMORY 0x06
#define NV_MMU_PTE_KIND_GENERIC_16BX2 0xFE

struct nv_device_info {
	uint32_t pte_kind;
	uint32_t gob_height_kind_gen;
	uint32_t sector_layout;
};

struct nv_device {
	struct nv_device_info info;
	int nvmap_fd;
};

/* We only care about 2D images so we can just use +1 for the tiling */
#define NV_TILING(y_log2) ((y_log2) + 1)

#define NV_GOB_WIDTH_B 64
#define NV_GOB_HEIGHT 8

static uint32_t
nv_tiling_y_log2(uint32_t tiling)
{
	assert(tiling > 0);
	return tiling - 1;
}

static uint32_t
nv_tiling_block_width_B(uint32_t tiling)
{
	if (tiling == 0)
		return 1;

	return NV_GOB_WIDTH_B;
}

static uint32_t
nv_tiling_block_height(uint32_t tiling)
{
	if (tiling == 0)
		return 1;

	return NV_GOB_HEIGHT << nv_tiling_y_log2(tiling);
}

static bool
nv_tiling_valid(uint32_t tiling, uint32_t height)
{
	if (tiling == 0)
		return true;

	/* We can never go smaller than 1 GOB height */
	if (tiling == 1)
		return true;

	return nv_tiling_block_height(tiling) < height * 2;
}

static uint16_t
nv_tiling_tile_mode(uint32_t tiling)
{
	if (tiling == 0)
		return 0;

	return nv_tiling_y_log2(tiling) << 4;
}

static uint64_t
nv_get_modifier(struct nv_device *nvdev,
		uint32_t cpp, uint32_t tiling)
{
	if (tiling == 0)
		return DRM_FORMAT_MOD_LINEAR;

	const uint32_t y_log2 = nv_tiling_y_log2(tiling);

	/* The Tegra driver only supports the old modifiers */
	if (nvdev->info.sector_layout == NV_GOB_SECTOR_LAYOUT_TEGRA) {
		return DRM_FORMAT_MOD_NVIDIA_16BX2_BLOCK(y_log2);
	}

	return DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0 /* Uncompressed */,
						     nvdev->info.sector_layout,
						     nvdev->info.gob_height_kind_gen,
						     nvdev->info.pte_kind, y_log2);
}

static uint32_t
nv_modifier_to_tiling(uint64_t modifier)
{
	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return 0;

	const uint32_t y_log2 = modifier & 0xf;
	return NV_TILING(y_log2);
}

static uint64_t
nv_shrink_modifier(uint64_t modifier, uint32_t height)
{
	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return DRM_FORMAT_MOD_LINEAR;

	while (true) {
		const uint32_t tiling = nv_modifier_to_tiling(modifier);
		if (nv_tiling_valid(tiling, height))
			return modifier;

		assert(tiling != NV_TILING(0));
		modifier--;
	}

	return DRM_FORMAT_MOD_INVALID;
}

/** Returns true if a is better than b */
static bool
nv_is_modifier_better(uint64_t a_mod, uint64_t b_mod)
{
	if (a_mod == DRM_FORMAT_MOD_INVALID)
		return false;

	if (b_mod == DRM_FORMAT_MOD_INVALID)
		return true;

	const uint32_t a_tiling = nv_modifier_to_tiling(a_mod);
	const uint32_t b_tiling = nv_modifier_to_tiling(b_mod);

	return a_tiling > b_tiling;
}

static uint64_t
nv_choose_modifier_from_list(struct driver *drv,
			     uint32_t format, uint32_t height,
			     const uint64_t *modifiers,
			     uint32_t modifier_count)
{
	struct nv_device *nvdev = drv->priv;
	const uint32_t cpp = drv_bytes_per_pixel_from_format(format, 0);

	uint64_t best_modifier = DRM_FORMAT_MOD_INVALID;
	uint32_t smallest_tiling = UINT32_MAX;
	for (uint32_t i = 0; i < modifier_count; i++) {
		const uint32_t tiling = nv_modifier_to_tiling(modifiers[i]);

		/* Re-create the modifier to ensure it's the right one for our
		 * device.
		 */
		const uint64_t modifier = nv_get_modifier(nvdev, cpp, tiling);
		if (modifiers[i] != modifier)
			continue;

		smallest_tiling = MIN(smallest_tiling, tiling);

		/* Reject modifiers with too big a tile size for the first pass */
		if (!nv_tiling_valid(tiling, height))
			continue;

		if (nv_is_modifier_better(modifier, best_modifier))
			best_modifier = modifier;
	}

	if (best_modifier != DRM_FORMAT_MOD_INVALID)
		return best_modifier;

	if (smallest_tiling == UINT32_MAX) {
		drv_loge("No supported modifier found\n");
		return DRM_FORMAT_MOD_INVALID;
	} else {
		const uint64_t modifier =
			nv_get_modifier(nvdev, cpp, smallest_tiling);
		drv_logd("No modifier found with suitible tile height. Falling "
			 "back to %"PRIx64" (block_height = %d)\n",
			 modifier, nv_tiling_block_height(smallest_tiling));

		return modifier;
	}
}

static void
nv_calculate_layout(struct bo *bo, uint64_t modifier)
{
	const uint32_t width = bo->meta.width;
	const uint32_t height = bo->meta.height;
	const uint32_t stride =
	    drv_stride_from_format(bo->meta.format, width, 0);
	const uint32_t tiling = nv_modifier_to_tiling(modifier);

	uint32_t stride_align, height_align;
	if (tiling == 0) {
		/* Linear requires 128B alignment for render */
		stride_align = 128;
		height_align = 256;
	} else {
		stride_align = nv_tiling_block_width_B(tiling);
		height_align = nv_tiling_block_height(tiling);
	};

	drv_bo_from_format(bo, stride, stride_align,
			   ALIGN(height, height_align),
			   bo->meta.format);

	bo->meta.tiling = tiling;
	bo->meta.format_modifier = modifier;
}

static const uint32_t render_target_formats[] = {
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ABGR2101010,
	DRM_FORMAT_ABGR16161616F,
};

static const uint32_t texture_source_formats[] = {
	DRM_FORMAT_R8,
	DRM_FORMAT_NV12,
	DRM_FORMAT_YVU420,
	DRM_FORMAT_YVU420_ANDROID,
	DRM_FORMAT_P010,
};

static void
nv_add_format_combinations(struct driver *drv, uint32_t format,
			   uint64_t use_flags)
{
	struct nv_device *nvdev = drv->priv;
	const uint32_t cpp = drv_bytes_per_pixel_from_format(format, 0);

	for (uint32_t y_log2 = 0; y_log2 <= 5; y_log2++) {
		const uint32_t tiling = NV_TILING(y_log2);
		const uint64_t modifier =
			nv_get_modifier(nvdev, cpp, tiling);

		struct format_metadata metadata = {
			.priority = 2 + y_log2, /* Prefer larger tiles */
			.tiling = tiling,
			.modifier = modifier,
		};
		drv_add_combination(drv, format, &metadata, use_flags);
	}
}

static void
nv_add_combinations(struct driver *drv)
{
	struct nv_device *nvdev = drv->priv;

	const uint64_t render_use_flags =
		BO_USE_RENDER_MASK | BO_USE_SCANOUT | BO_USE_FRONT_RENDERING;
	uint64_t texture_use_flags =
		BO_USE_TEXTURE_MASK | BO_USE_HW_VIDEO_DECODER;
	const uint64_t sw_flags =
		(BO_USE_RENDERSCRIPT | BO_USE_SW_MASK | BO_USE_LINEAR);

	drv_add_combinations(drv, render_target_formats,
			     ARRAY_SIZE(render_target_formats),
			     &LINEAR_METADATA, render_use_flags);

	drv_add_combinations(drv, texture_source_formats,
			     ARRAY_SIZE(texture_source_formats),
			     &LINEAR_METADATA, texture_use_flags);

	/* The camera stack standardizes on NV12 for YUV buffers. */
	/* YVU420 and NV12 formats for camera, display and encoding. */
	drv_modify_combination(drv, DRM_FORMAT_NV12, &LINEAR_METADATA,
			       BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE | BO_USE_SCANOUT |
				   BO_USE_HW_VIDEO_ENCODER);

	for (uint32_t i = 0; i < ARRAY_SIZE(render_target_formats); i++) {
		nv_add_format_combinations(drv, render_target_formats[i],
					   render_use_flags & ~sw_flags);
	}

	for (uint32_t i = 0; i < ARRAY_SIZE(texture_source_formats); i++) {
		nv_add_format_combinations(drv, texture_source_formats[i],
					   texture_use_flags & ~sw_flags);
	}
}

static struct nv_device *
nv_device_alloc()
{
	struct nv_device *nvdev;

	nvdev = calloc(1, sizeof(*nvdev));
	nvdev->nvmap_fd = -1;

	return nvdev;
}


static void
nv_device_destroy(struct nv_device *nvdev)
{
	if (nvdev->nvmap_fd >= 0)
		close(nvdev->nvmap_fd);
	free(nvdev);
}

static void
nv_close(struct driver *drv)
{
	nv_device_destroy(drv->priv);
	drv->priv = NULL;
}

#define DRM_FOURCC_STR(format) \
	{ format >> 0, format >> 8, format >> 16, format >> 24, 0 }

static int
nvmap_bo_create_for_modifier(struct bo *bo, uint32_t width, uint32_t height,
			     uint32_t format, const uint64_t modifier)
{
	struct nv_device *nvdev = bo->drv->priv;

	nv_calculate_layout(bo, modifier);

	const uint32_t tiling = nv_modifier_to_tiling(modifier);
	const uint32_t tile_mode = nv_tiling_tile_mode(tiling);

	const uint64_t bo_size = ALIGN(bo->meta.total_size, 0x1000);

	const char format_fourcc[] = DRM_FOURCC_STR(format);
	drv_logd("Allocating new BO: %dx%d, fourcc = %s, size = %"PRId64" "
		 "pte_kind = 0x%x, tile_mode = 0x%x, modifier = 0x%"PRIx64"\n",
		 width, height, format_fourcc, bo_size,
		 nvdev->info.pte_kind, tile_mode, modifier);

	struct nvmap_create_handle req = {
		.size = bo_size,
	};
	int err = ioctl(nvdev->nvmap_fd, NVMAP_IOC_CREATE, &req);
	if (err) {
		drv_loge("NVMAP_IOC_CREATE failed with %s\n", strerror(-err));
		return err;
	}

	bo->handle.u32 = req.handle;

	uint32_t align = 128;
	if (bo->meta.tiling != 0)
		align = nv_tiling_block_width_B(bo->meta.tiling) * nv_tiling_block_height(bo->meta.tiling);
	uint32_t flags = (0x1002 << 16) | 0x1ul;
	struct nvmap_alloc_handle alloc = {
		.handle = req.handle,
		.heap_mask = 1ul << 30,
		.flags = flags,
		.align = align,
		.numa_nid = -1,
	};
	err = ioctl(nvdev->nvmap_fd, NVMAP_IOC_ALLOC, &alloc);
	if (err) {
		drv_loge("NVMAP_IOC_ALLOC failed with %s\n", strerror(-err));
		return err;
	}

	return 0;
}

static int
tegra_bo_create_for_modifier(struct bo *bo, uint32_t width, uint32_t height,
			     uint32_t format, const uint64_t modifier)
{
	struct nv_device *nvdev = bo->drv->priv;
	int err;

	/* We allocate on the nvmap FD and then move to the tegra fd. */
	err = nvmap_bo_create_for_modifier(bo, width, height, format, modifier);
	if (err)
		return err;

	/* All paths below close the nvmap handle */
	const uint32_t nvmap_handle = bo->handle.u32;
	bo->handle.u32 = 0;

	struct nvmap_create_handle prime_fd = {
		.handle = nvmap_handle,
	};
	err = ioctl(nvdev->nvmap_fd, NVMAP_IOC_GET_FD, &prime_fd);
	int close_err = ioctl(nvdev->nvmap_fd, NVMAP_IOC_FREE, nvmap_handle);
	if (close_err) {
		drv_loge("NVMAP_IOC_FREE failed with %s\n",
			 strerror(-close_err));
		return close_err;
	}
	if (err) {
		drv_loge("NVMAP_IOC_GET_FD failed with %s\n",
			 strerror(-err));
		return err;
	}

	uint32_t handle;
	err = drmPrimeFDToHandle(bo->drv->fd, prime_fd.fd, &handle);
	close(prime_fd.fd);
	if (err) {
		drv_loge("drmPrimeFDToHandle() failed with %s\n",
			 strerror(errno));
		return -errno;
	}

	bo->handle.u32 = handle;

	return 0;
}

static int
tegra_bo_create_with_modifiers(struct bo *bo, uint32_t width,
			       uint32_t height, uint32_t format,
			       const uint64_t *modifiers,
			       uint32_t modifier_count)
{
	const uint64_t modifier =
		nv_choose_modifier_from_list(bo->drv, format, height,
					     modifiers, modifier_count);
	if (modifier == DRM_FORMAT_MOD_INVALID) {
		drv_loge("Invalid modifier list\n");
		return -EINVAL;
	}

	return tegra_bo_create_for_modifier(bo, width, height, format, modifier);
}

static int
tegra_bo_create(struct bo *bo, uint32_t width, uint32_t height,
	        uint32_t format, uint64_t flags)
{
	struct combination *combo = drv_get_combination(bo->drv, format, flags);

	/* If we support one modifier, we support all the smaller versions
	 * of that same modifier.  Choose the appropriate one.
	 */
	const uint64_t modifier =
		nv_shrink_modifier(combo->metadata.modifier, height);

	if (!combo) {
		drv_loge("invalid format = %d, flags = %" PRIx64 " combination\n", format, flags);
		return -EINVAL;
	}

	return tegra_bo_create_for_modifier(bo, width, height,
					    format, modifier);
}

static void *
tegra_bo_map(struct bo *bo, struct vma *vma, uint32_t map_flags)
{
	int err;

	struct drm_tegra_gem_mmap gem_map = {
		.handle = bo->handle.u32,
	};
	err = drmCommandWriteRead(bo->drv->fd, DRM_TEGRA_GEM_MMAP,
				  &gem_map, sizeof(gem_map));
	if (err) {
		drv_loge("DRM_TEGRA_GEM_MMAP failed with %s\n",
			 strerror(errno));
		return MAP_FAILED;
	}

	vma->length = bo->meta.total_size;

	drv_logd("Mapping BO: %d, map_offset=%"PRIx64", size = %"PRIx64"\n",
		 bo->handle.u32, (uint64_t)gem_map.offset,
		 (uint64_t)bo->meta.total_size);

	return mmap(0, bo->meta.total_size, drv_get_prot(map_flags),
		    MAP_SHARED, bo->drv->fd, gem_map.offset);
}

static int
tegra_init(struct driver *drv)
{
	struct nv_device *nvdev;
	int err = 0;

	nvdev = nv_device_alloc();
	if (nvdev == NULL)
		return -ENOMEM;

	drmDevicePtr dev;
	if (drmGetDevice2(drv->fd, 0, &dev) == 0) {
		if (strcmp(dev->deviceinfo.platform->compatible[0], "nvidia,tegra194-host1x") == 0) {
			nvdev->info.pte_kind = NV_MMU_PTE_KIND_GENERIC_MEMORY;
			nvdev->info.gob_height_kind_gen = NV_GOB_HEIGHT_KIND_G80;
			nvdev->info.sector_layout = NV_GOB_SECTOR_LAYOUT_FERMI;
		} else if (strcmp(dev->deviceinfo.platform->compatible[0], "nvidia,tegra124-host1x") == 0 ||
			   strcmp(dev->deviceinfo.platform->compatible[0], "nvidia,tegra210-host1x") == 0 ||
			   strcmp(dev->deviceinfo.platform->compatible[0], "nvidia,tegra196-host1x") == 0) {
			nvdev->info.pte_kind = NV_MMU_PTE_KIND_GENERIC_16BX2;
			nvdev->info.gob_height_kind_gen = NV_GOB_HEIGHT_KIND_FERMI;
			nvdev->info.sector_layout = NV_GOB_SECTOR_LAYOUT_TEGRA;
		} else {
			err = -ENOTSUP;
			goto fail;
		}
		drmFreeDevice(&dev);
	}

	nvdev->nvmap_fd = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	if (nvdev->nvmap_fd < 0)
		goto fail;

	drv->priv = nvdev;
	nv_add_combinations(drv);

	return 0;

fail:
	nv_device_destroy(drv->priv);
	return err;
}

const struct backend backend_tegra = {
	.name = "tegra",
	.init = tegra_init,
	.close = nv_close,
	.bo_create = tegra_bo_create,
	.bo_create_with_modifiers = tegra_bo_create_with_modifiers,
	.bo_destroy = drv_gem_bo_destroy,
	.bo_import = drv_prime_bo_import,
	.bo_export = drv_prime_bo_export,
	.bo_map = tegra_bo_map,
	.bo_unmap = drv_bo_munmap,
	.resolve_format_and_use_flags = drv_resolve_format_and_use_flags_helper,
};

static void *
nvidia_bo_map(struct bo *bo, struct vma *vma, uint32_t map_flags)
{
	int err;

	struct drm_nvidia_gem_map_offset_params gem_map = {
		.handle = bo->handle.u32,
	};
	err = drmCommandWriteRead(bo->drv->fd, DRM_NVIDIA_GEM_MAP_OFFSET,
				  &gem_map, sizeof(gem_map));
	if (err) {
		drv_loge("DRM_NVIDIA_GEM_MAP_OFFSET failed with %s\n",
			 strerror(errno));
		return MAP_FAILED;
	}

	vma->length = bo->meta.total_size;

	drv_logd("Mapping BO: %d, map_offset=%"PRIx64", size = %"PRIx64"\n",
		 bo->handle.u32, (uint64_t)gem_map.offset,
		 (uint64_t)bo->meta.total_size);

	return mmap(0, bo->meta.total_size, drv_get_prot(map_flags),
		    MAP_SHARED, bo->drv->fd, gem_map.offset);
}

static int
nvidia_init(struct driver *drv)
{
	struct nv_device *nvdev;
	int err = 0;

	nvdev = nv_device_alloc();
	if (nvdev == NULL)
		return -ENOMEM;

	struct drm_nvidia_get_dev_info_params dev_info_params;
	err = drmCommandWriteRead(drv->fd, DRM_NVIDIA_GET_DEV_INFO,
				  &dev_info_params, sizeof(dev_info_params));
	if (err)
		return err;

	nvdev->info.pte_kind = dev_info_params.generic_page_kind;
	nvdev->info.gob_height_kind_gen = dev_info_params.page_kind_generation;
	nvdev->info.sector_layout = dev_info_params.sector_layout;

	nvdev->nvmap_fd = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	if (nvdev->nvmap_fd < 0)
		goto fail;

	drv->priv = nvdev;
	nv_add_combinations(drv);

	return 0;

fail:
	nv_device_destroy(nvdev);
	return err;
}

const struct backend backend_nvidia = {
	.name = "nvidia-drm",
	.init = nvidia_init,
	.close = nv_close,
	.bo_create = tegra_bo_create,
	.bo_create_with_modifiers = tegra_bo_create_with_modifiers,
	.bo_destroy = drv_gem_bo_destroy,
	.bo_import = drv_prime_bo_import,
	.bo_export = drv_prime_bo_export,
	.bo_map = nvidia_bo_map,
	.bo_unmap = drv_bo_munmap,
	.resolve_format_and_use_flags = drv_resolve_format_and_use_flags_helper,
};
#endif /* DRV_NVMAP */
