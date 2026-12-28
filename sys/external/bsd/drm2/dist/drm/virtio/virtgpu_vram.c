/*	$NetBSD$ */

/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2021 Intel Corporation.
 *
 * Ported by the smolBSD Project (2026) from Linux virtgpu_vram.c for
 * the netbsd-11-era drm2/virtio in this tree.
 *
 * Host3D blob resources: the memory lives on the host, but the device
 * exposes a host-visible shared-memory region (virtio SHM capability,
 * populated by qemu's virtio-gpu hostmem= property) which both sides
 * map.  A vram object reserves a range of that region here in the
 * guest's physical address space (host_visible_mm), tells the host to
 * back the resource there with RESOURCE_MAP_BLOB, and userspace maps
 * it through the driver gem uvm pager (virtio_gpu_gem_uvm_fault
 * pmap_enter()s the region's guest-physical pages -- there is no
 * struct vm_page backing and no io_remap_pfn_range on NetBSD).
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include "virtgpu_drv.h"

static void
virtio_gpu_vram_free(struct drm_gem_object *obj)
{
	struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
	struct virtio_gpu_device *vgdev = obj->dev->dev_private;
	struct virtio_gpu_object_vram *vram = to_virtio_gpu_vram(bo);
	bool unmap;

	if (bo->created) {
		spin_lock(&vgdev->host_visible_lock);
		unmap = drm_mm_node_allocated(&vram->vram_node) &&
		    vram->map_state == VIRTIO_GPU_VRAM_STATE_OK;
		spin_unlock(&vgdev->host_visible_lock);

		if (unmap)
			virtio_gpu_cmd_resource_unmap(vgdev, bo);
		virtio_gpu_cmd_unref_resource(vgdev, bo->hw_res_handle);
	}

	virtio_gpu_resource_id_put(vgdev, bo->hw_res_handle);

	spin_lock(&vgdev->host_visible_lock);
	if (drm_mm_node_allocated(&vram->vram_node))
		drm_mm_remove_node(&vram->vram_node);
	spin_unlock(&vgdev->host_visible_lock);

	drm_gem_free_mmap_offset(obj);
	drm_gem_object_release(obj);
	kfree(vram);
}

static const struct drm_gem_object_funcs virtio_gpu_vram_funcs = {
	.free = virtio_gpu_vram_free,
	.open = virtio_gpu_gem_object_open,
	.close = virtio_gpu_gem_object_close,
};

bool
virtio_gpu_is_vram(struct virtio_gpu_object *bo)
{
	return bo->base.base.funcs == &virtio_gpu_vram_funcs;
}

static int
virtio_gpu_vram_map(struct virtio_gpu_device *vgdev,
		    struct virtio_gpu_object *bo)
{
	struct virtio_gpu_object_vram *vram = to_virtio_gpu_vram(bo);
	uint64_t offset;
	int ret;

	if (!vgdev->has_host_visible)
		return -EINVAL;

	spin_lock(&vgdev->host_visible_lock);
	ret = drm_mm_insert_node(&vgdev->host_visible_mm, &vram->vram_node,
				 bo->base.base.size);
	spin_unlock(&vgdev->host_visible_lock);
	if (ret)
		return ret;

	/* offset inside the shared window, as seen by the host */
	offset = vram->vram_node.start - vgdev->host_visible_region.addr;

	ret = virtio_gpu_cmd_resource_map(vgdev, bo, offset);
	if (ret)
		goto err_remove_node;

	return 0;

err_remove_node:
	spin_lock(&vgdev->host_visible_lock);
	drm_mm_remove_node(&vram->vram_node);
	spin_unlock(&vgdev->host_visible_lock);
	return ret;
}

int
virtio_gpu_vram_create(struct virtio_gpu_device *vgdev,
		       struct virtio_gpu_object_params *params,
		       struct virtio_gpu_object **bo_ptr)
{
	struct drm_gem_object *obj;
	struct virtio_gpu_object_vram *vram;
	int ret;

	vram = kzalloc(sizeof(*vram), GFP_KERNEL);
	if (!vram)
		return -ENOMEM;

	obj = &vram->base.base.base;
	obj->funcs = &virtio_gpu_vram_funcs;

	params->size = roundup(params->size, PAGE_SIZE);
	drm_gem_private_object_init(vgdev->ddev, obj, params->size);

	ret = drm_gem_create_mmap_offset(obj);
	if (ret) {
		kfree(vram);
		return ret;
	}

	ret = virtio_gpu_resource_id_get(vgdev, &vram->base.hw_res_handle);
	if (ret) {
		drm_gem_free_mmap_offset(obj);
		kfree(vram);
		return ret;
	}

	virtio_gpu_cmd_resource_create_blob(vgdev, &vram->base, params,
					    NULL, 0);

	if (params->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE) {
		ret = virtio_gpu_vram_map(vgdev, &vram->base);
		if (ret) {
			virtio_gpu_vram_free(obj);
			return ret;
		}
	}

	*bo_ptr = &vram->base;
	return 0;
}
