#pragma once

#include "addon.hpp"
#include "dxhelpers.h"
#include <reshade_api_resource.hpp>
#include <reshade_api_pipeline.hpp>
#include <span>

namespace reshade::api
{
	struct device;
	struct command_list;
	struct command_queue;
	struct rt_instance_desc;
	enum class format : uint32_t;
}

namespace reshade::api
{
	RESHADE_DEFINE_HANDLE(alloc);
}

void doDeferredDeletes();
void doDeferredDeletesAll();
void deferDestroyHandle(reshade::api::device *device, reshade::api::alloc alloc);
void deferDestroyHandle(reshade::api::device *device, reshade::api::resource res);
void deferDestroyHandle(reshade::api::device *device, reshade::api::resource_view view);

template<class T> 
struct delayFreedHandle
{
	delayFreedHandle() = default;
	delayFreedHandle(reshade::api::device *d, T res)
		: _device(d)
		, _handle(res)
	{

	}

	delayFreedHandle(delayFreedHandle<T> &&other)
	{
		_handle = other._handle;
		_device = other._device;
		other._handle.handle = 0;
		other._device = nullptr;
	}

	delayFreedHandle<T> &operator=(delayFreedHandle<T> &&other)
	{
		_handle = other._handle;
		_device = other._device;
		other._handle.handle = 0;
		other._device = nullptr;
		return *this;
	}

	~delayFreedHandle()
	{
		free();
	}

	void free()
	{
		if (_handle.handle)
		{
			deferDestroyHandle(_device, _handle);
			_handle.handle = 0;
		}
	}

	T& handle() { return _handle;  }

private:

	delayFreedHandle(delayFreedHandle<T> &) = delete;
	delayFreedHandle<T> &operator=(delayFreedHandle<T> &) = delete;

	T _handle = { 0 };
	reshade::api::device *_device = nullptr;
};

using scopedalloc = delayFreedHandle<reshade::api::alloc>;
using scopedresource = delayFreedHandle<reshade::api::resource>;
using scopedresourceview = delayFreedHandle<reshade::api::resource_view>;

struct BlasBuildDesc
{
	struct
	{
		uint64_t res;
		uint32_t offset;
		uint32_t count;
		uint32_t stride;
		reshade::api::format fmt;
	} vb;

	struct
	{
		uint64_t res;
		uint32_t offset;
		uint32_t count;
		reshade::api::format fmt;
	} ib;

	bool transparent = false;
	bool alphatest = false;
};

struct TlasInstance
{
	reshade::api::resource bvh;
	float transform[3][4];
};

struct TlasBuildDesc
{
	std::span<reshade::api::rt_instance_desc> instances;
};

// one buffer for the scratch memory of all builds. they already run one after the other, because of the barriers for their
// results, so they can use the same memory. each build needs a barrier for this buffer after it. buildAnimatedBlases splits it up
class ScratchBuffer
{
public:
	reshade::api::resource get(reshade::api::device *d, uint64_t size);
	void free();

private:
	scopedresource m_buffer;
	uint64_t m_size = 0;
};

class BlasPool;
reshade::api::buffer_range buildBlas(reshade::api::device* d3d9On12Device,
				   reshade::api::command_list *cmdlist,
				   reshade::api::command_queue* cmdqueue,
				   const BlasBuildDesc& desc,
				   bool allow_compaction,
				   BlasPool &pool,
				   ScratchBuffer &scratch_buffer);

// for BLASes that are built again in most frames. the gpu can build all of them at the same time. each one keeps its memory if it
// is large enough, otherwise it is replaced. blases has an element for each desc, which is empty for a new BLAS
void buildAnimatedBlases(reshade::api::command_list *cmdlist,
	std::span<const BlasBuildDesc> descs,
	std::span<reshade::api::buffer_range> blases,
	BlasPool &pool,
	ScratchBuffer &scratch_buffer);

scopedresource buildTlas(reshade::api::command_list* cmdlist,
	reshade::api::command_queue *cmdqueue,
	const TlasBuildDesc &desc,
	ScratchBuffer &scratch_buffer);

inline const DXGI_FORMAT to_native_d3d12(reshade::api::format value)
{
	return static_cast<DXGI_FORMAT>(value);
}

reshade::api::resource lock_resource(reshade::api::device *device9, reshade::api::command_queue* cmdqueue12, reshade::api::resource d3d9resource);
void unlock_resource(reshade::api::device *device9, uint64_t signal, ID3D12Fence* fence, reshade::api::resource d3d9resource);
