#include "dxhelpers.h"

#include <algorithm>
#include <shared_mutex>
#include <thread>
#include <reshade.hpp>
#include <d3d9/d3d9_device.hpp>
#include <d3d9/d3d9on12_device.hpp>

#include "Shaders\RaytracingHlslCompat.h"
#include "raytracing.h"
#include "blas_pool.h"
#include "profiling.h"

using namespace reshade::api;

struct DeferDeleteData
{
	std::vector<std::pair<device*, uint64_t>> todelete;
};

constexpr uint32_t MaxDeferredFrames = 4;
constexpr uint32_t HandleTypeCount = 3;
static DeferDeleteData s_frameDeleteData[MaxDeferredFrames][HandleTypeCount];
static DeferDeleteData s_deleteData[HandleTypeCount];
static std::thread s_deleteJob;
static uint32_t s_frameIndex = 0;
static std::shared_mutex s_mutex;

void doDeferredDeletes(DeferDeleteData* delete_data, uint32_t type_index)
{
	const int i = type_index;
	{
		//static char buff[32];
		//sprintf_s(buff, "delete_count=%d", (int)delete_data[i].todelete.size());
		//PROFILE_SCOPE_DATA("doDeferredDeletes_loop", buff);

		for (auto &pair : delete_data[i].todelete)
		{
			device *device = pair.first;
			if (i == 0)
			{
				device->destroy_resource_view((resource_view)pair.second);
			}
			else if (i == 1)
			{
				device->destroy_resource((resource)pair.second);
			}
			else if (i == 2)
			{
				free((void *)pair.second);
			}
			else
			{
				assert(false);
			}
		}
	}
	delete_data[i].todelete.clear();
}

void doDeferredDeletes()
{
	PROFILE_SCOPE("doDeferredDeletes");
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	if (s_deleteJob.joinable())
	{
		PROFILE_SCOPE("doDeferredDeletesWait");
		s_deleteJob.join();
	}	

	const uint32_t index = s_frameIndex % MaxDeferredFrames;
	const uint32_t deleteIndex = (index + 1) % MaxDeferredFrames;

	for (uint32_t i = 0; i < HandleTypeCount; i++)
	{
		std::swap(s_frameDeleteData[deleteIndex][i], s_deleteData[i]);
	}

	// delete oldest frame
	s_deleteJob = std::thread{
		[&]()
		{
			// bug in tracy does not like this
			//PROFILE_SCOPE("doDeferredDeletesJob");
			doDeferredDeletes(s_deleteData, 0);
			doDeferredDeletes(s_deleteData, 1);
			doDeferredDeletes(s_deleteData, 2);
		}
	};

	s_frameIndex++;
}

void doDeferredDeletesAll()
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	for(uint32_t index = 0; index < MaxDeferredFrames; index++)
		doDeferredDeletes(s_frameDeleteData[index], 0);

	for (uint32_t index = 0; index < MaxDeferredFrames; index++)
		doDeferredDeletes(s_frameDeleteData[index], 1);

	for (uint32_t index = 0; index < MaxDeferredFrames; index++)
		doDeferredDeletes(s_frameDeleteData[index], 2);
}

void deferDestroyHandle(reshade::api::device* device, reshade::api::alloc alloc)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	const uint32_t index = s_frameIndex % MaxDeferredFrames;

	auto iter = std::find_if(
		s_frameDeleteData[index][2].todelete.begin(),
		s_frameDeleteData[index][2].todelete.end(), [&](auto &handle) {
			return handle.second == alloc.handle;
	});

	if (iter == s_frameDeleteData[index][2].todelete.end())
	{
		s_frameDeleteData[index][2].todelete.push_back({ device,alloc.handle });
	}
}

void deferDestroyHandle(device* device, resource res)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	const uint32_t index = s_frameIndex % MaxDeferredFrames;

	auto iter = std::find_if(
		s_frameDeleteData[index][1].todelete.begin(),
		s_frameDeleteData[index][1].todelete.end(), [&](auto &handle) {
			return handle.second == res.handle;
	});

	if (iter == s_frameDeleteData[index][1].todelete.end())
	{
		s_frameDeleteData[index][1].todelete.push_back({ device,res.handle });
	}	
}

void deferDestroyHandle(device *device, resource_view view)
{
	const std::unique_lock<std::shared_mutex> lock(s_mutex);

	const uint32_t index = s_frameIndex % MaxDeferredFrames;

	auto iter = std::find_if(
		s_frameDeleteData[index][0].todelete.begin(),
		s_frameDeleteData[index][0].todelete.end(), [&](auto &handle) {
			return handle.second == view.handle;
	});

	if (iter == s_frameDeleteData[index][0].todelete.end())
	{
		s_frameDeleteData[index][0].todelete.push_back({ device,view.handle });
	}
}

resource getd3d12resource(Direct3DDevice9On12 *device, command_queue* cmdqueue, resource res)
{
	IDirect3DResource9 *d3d9res = reinterpret_cast<IDirect3DResource9 *>(res.handle);
	ID3D12CommandQueue *d3d12queue = reinterpret_cast<ID3D12CommandQueue *>(cmdqueue->get_native());
	//ID3D12CommandQueue *d3d12queue =(D3D12CommandQueue*)cmdqueue;// reinterpret_cast<ID3D12CommandQueue *>(cmdqueue->get_native());

	ID3D12Resource *d3d12res = nullptr;
	//device->UnwrapUnderlyingResource(d3d9res, d3d12queue, IID_PPV_ARGS(&d3d12res));

	IDirect3DDevice9On12 *d3d9on12 = device->_orig;
	ThrowIfFailed(d3d9on12->UnwrapUnderlyingResource(d3d9res, d3d12queue, IID_PPV_ARGS(&d3d12res)));

	return { uint64_t(d3d12res) };
}

void returnd3d12resource(Direct3DDevice9On12 *device, uint64_t signal, ID3D12Fence *fence, resource res)
{
	IDirect3DResource9 *d3d9res = reinterpret_cast<IDirect3DResource9 *>(res.handle);

	IDirect3DDevice9On12 *d3d9on12 = device->_orig;

	uint32_t signal_count = 0;
	if (fence)
	{
		signal_count = 1;
	}
	ThrowIfFailed(d3d9on12->ReturnUnderlyingResource(d3d9res, signal_count, &signal, &fence));
}

struct AccelerationStructureBuffers
{
	ID3D12Resource* pScratch;
	ID3D12Resource* pResult;
	ID3D12Resource* pInstanceDesc;    // Used only for top-level AS
};

ID3D12Resource* createBuffer(ID3D12Device5* pDevice, uint64_t size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState)
{
	static const D3D12_HEAP_PROPERTIES kDefaultHeapProps =
	{
		D3D12_HEAP_TYPE_DEFAULT,
		D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
		D3D12_MEMORY_POOL_UNKNOWN,
		0,
		0
	};

	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Alignment = 0;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Flags = flags;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.Height = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	bufDesc.MipLevels = 1;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.SampleDesc.Quality = 0;
	bufDesc.Width = size;

	ID3D12Resource *pBuffer;
	ThrowIfFailed(pDevice->CreateCommittedResource(&kDefaultHeapProps, D3D12_HEAP_FLAG_NONE, &bufDesc, initState, nullptr, IID_PPV_ARGS(&pBuffer)));
	return pBuffer;
}

inline scopedresource allocateUAVBuffer(device *d, uint64_t bufferSize, resource_usage usage, const wchar_t *resourceName = nullptr)
{
	resource_desc desc(bufferSize, memory_heap::gpu_only, usage);

	resource res;
	ThrowIfFailed(d->create_resource(desc, nullptr, usage, &res));

	return scopedresource(d, res);
}

AccelerationStructureBuffers build_bvh_native(ID3D12Device5* pDevice, ID3D12GraphicsCommandList4* pCmdList, const BlasBuildDesc &desc, ID3D12Resource* vb, ID3D12Resource* ib)
{
	D3D12_RAYTRACING_GEOMETRY_DESC geomDesc = {};
	geomDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	geomDesc.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress() + desc.vb.offset;
	geomDesc.Triangles.VertexBuffer.StrideInBytes = desc.vb.stride;
	geomDesc.Triangles.VertexFormat = to_native_d3d12(desc.vb.fmt);
	geomDesc.Triangles.VertexCount = desc.vb.count;
	geomDesc.Triangles.IndexBuffer = ib->GetGPUVirtualAddress() + desc.ib.offset;
	geomDesc.Triangles.IndexCount = desc.ib.count;
	geomDesc.Triangles.IndexFormat = to_native_d3d12(desc.ib.fmt);
	geomDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;

	// Get the size requirements for the scratch and AS buffers
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
	inputs.NumDescs = 1;
	inputs.pGeometryDescs = &geomDesc;
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
	pDevice->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

	// Create the buffers. They need to support UAV, and since we are going to immediately use them, we create them with an unordered-access state
	AccelerationStructureBuffers buffers;
	buffers.pScratch = createBuffer(pDevice, info.ScratchDataSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	buffers.pResult = createBuffer(pDevice, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

	// Create the bottom-level AS
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC asDesc = {};
	asDesc.Inputs = inputs;
	asDesc.DestAccelerationStructureData = buffers.pResult->GetGPUVirtualAddress();
	asDesc.ScratchAccelerationStructureData = buffers.pScratch->GetGPUVirtualAddress();

	pCmdList->BuildRaytracingAccelerationStructure(&asDesc, 0, nullptr);

	// We need to insert a UAV barrier before using the acceleration structures in a raytracing operation
	D3D12_RESOURCE_BARRIER uavBarrier = {};
	uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	uavBarrier.UAV.pResource = buffers.pResult;
	pCmdList->ResourceBarrier(1, &uavBarrier);

	return buffers;
}

resource ScratchBuffer::get(device *d, uint64_t size)
{
	if (size > m_size)
	{
		// round up, so it only grows a few times. the old buffer is destroyed once the gpu is done with it
		constexpr uint64_t Granularity = 1024 * 1024;
		m_size = (size + Granularity - 1) / Granularity * Granularity;
		m_buffer.free();
		m_buffer = allocateUAVBuffer(d, m_size, resource_usage::unordered_access);
	}
	return m_buffer.handle();
}

void ScratchBuffer::free()
{
	m_buffer.free();
	m_size = 0;
}

static rt_geometry_desc get_geometry_desc(const BlasBuildDesc &desc)
{
	rt_geometry_desc geomDesc = {};
	geomDesc.type = rt_geometry_type::triangles;
	geomDesc.triangle_geo_descs.vertex_buffer = {
		.buffer = desc.vb.res,
		.offset = desc.vb.offset,
		.stride = desc.vb.stride,
	};
	geomDesc.triangle_geo_descs.vertex_format = desc.vb.fmt;
	geomDesc.triangle_geo_descs.vertex_count = desc.vb.count;
	geomDesc.triangle_geo_descs.index_buffer = {
		.buffer = desc.ib.res,
		.offset = desc.ib.offset,
	};
	geomDesc.triangle_geo_descs.index_count = desc.ib.count;
	geomDesc.triangle_geo_descs.index_format = desc.ib.fmt;
	geomDesc.flags = rt_geometry_flags::no_duplicate_anyhit_invocation;

	const bool opaque = !(desc.transparent || desc.alphatest);
	if (opaque)
	{
		geomDesc.flags |= rt_geometry_flags::opaque;
	}
	return geomDesc;
}

// geometry has to outlive the inputs
static rt_build_acceleration_structure_inputs get_blas_inputs(const rt_geometry_desc &geometry, rt_acceleration_structure_build_flags flags)
{
	rt_build_acceleration_structure_inputs inputs = {};
	inputs.descs_layout = rt_elements_layout::array;
	inputs.flags = flags;
	inputs.desc_count = 1;
	inputs.geometry_desc_array = &geometry;
	inputs.type = rt_acceleration_structure_type::bottom_level;
	return inputs;
}

buffer_range buildBlas(device* device9,
				   command_list *cmdlist,
				   command_queue *cmdqueue,
				   const BlasBuildDesc &desc,
				   bool allow_compaction,
				   BlasPool &pool,
				   ScratchBuffer &scratch_buffer)
{
	PROFILE_SCOPE("buildBlas");
	Direct3DDevice9On12 *d3d9on12 = ((Direct3DDevice9 *)device9)->_d3d9on12_device;
	assert(d3d9on12);

	device *device12 = cmdlist->get_device();

	rt_acceleration_structure_build_flags flags = rt_acceleration_structure_build_flags::prefer_fast_trace;
	if (allow_compaction)
		flags |= rt_acceleration_structure_build_flags::allow_compaction;

	// Get the size requirements for the scratch and AS buffers
	const rt_geometry_desc geomDesc = get_geometry_desc(desc);
	const rt_build_acceleration_structure_inputs inputs = get_blas_inputs(geomDesc, flags);

	rt_acceleration_structure_prebuild_info info = {};
	device12->get_rt_acceleration_structure_prebuild_info(&inputs, &info);

	// Create the buffers. They need to support UAV, and since we are going to immediately use them, we create them with an unordered-access state
	const resource scratch = scratch_buffer.get(device12, info.scratch_data_size_in_bytes);
	const buffer_range bvh = pool.allocate(device12, info.result_data_max_size_in_bytes);

	// Create the bottom-level AS
	rt_build_acceleration_structure_desc asDesc = {};
	asDesc.inputs = inputs;
	asDesc.dest_data = bvh;
	asDesc.scratch_data = { .buffer = scratch };

	// the last frame can still be tracing against a BLAS that used this memory before
	cmdlist->barrier(bvh.buffer, resource_usage::unordered_access, resource_usage::unordered_access);

	cmdlist->build_acceleration_structure(&asDesc, 0, nullptr);

	// We need to insert a UAV barrier before using the acceleration structures in a raytracing operation
	cmdlist->barrier(bvh.buffer, resource_usage::unordered_access, resource_usage::unordered_access);
	cmdlist->barrier(scratch, resource_usage::unordered_access, resource_usage::unordered_access);

	return bvh;
}

void buildAnimatedBlases(command_list *cmdlist,
	std::span<const BlasBuildDesc> descs,
	std::span<buffer_range> blases,
	BlasPool &pool,
	ScratchBuffer &scratch_buffer)
{
	PROFILE_SCOPE("buildAnimatedBlases");
	assert(descs.size() == blases.size());
	if (descs.empty())
		return;

	device *const device12 = cmdlist->get_device();
	constexpr uint64_t ScratchAlignment = 256; // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

	std::vector<rt_geometry_desc> geometry;
	geometry.reserve(descs.size());
	std::vector<uint64_t> scratch_offsets(descs.size());
	std::vector<resource> written; // without duplicates, since the BLASes share a few buffers
	uint64_t scratch_size = 0;
	const auto get_inputs = [&](size_t i) { return get_blas_inputs(geometry[i], rt_acceleration_structure_build_flags::prefer_fast_build); };

	for (size_t i = 0; i < descs.size(); i++)
	{
		geometry.push_back(get_geometry_desc(descs[i]));
		const rt_build_acceleration_structure_inputs inputs = get_inputs(i);
		rt_acceleration_structure_prebuild_info info = {};
		device12->get_rt_acceleration_structure_prebuild_info(&inputs, &info);

		scratch_offsets[i] = scratch_size;
		scratch_size += (info.scratch_data_size_in_bytes + ScratchAlignment - 1) & ~(ScratchAlignment - 1);

		if (blases[i].buffer == 0 || blases[i].size < info.result_data_max_size_in_bytes)
		{
			pool.free(blases[i]);
			blases[i] = pool.allocate(device12, info.result_data_max_size_in_bytes);
		}
		if (std::find(written.begin(), written.end(), blases[i].buffer) == written.end())
			written.push_back(blases[i].buffer);
	}
	const resource scratch = scratch_buffer.get(device12, scratch_size);
	written.push_back(scratch);

	// before the builds because the last frame can still be tracing against this memory, and after them for this frame's trace
	const std::vector<resource_usage> usages(written.size(), resource_usage::unordered_access);
	cmdlist->barrier(uint32_t(written.size()), written.data(), usages.data(), usages.data());
	for (size_t i = 0; i < descs.size(); i++)
	{
		rt_build_acceleration_structure_desc asDesc = {};
		asDesc.inputs = get_inputs(i);
		asDesc.dest_data = blases[i];
		asDesc.scratch_data = { .buffer = scratch, .offset = scratch_offsets[i] };
		cmdlist->build_acceleration_structure(&asDesc, 0, nullptr);
	}
	cmdlist->barrier(uint32_t(written.size()), written.data(), usages.data(), usages.data());
}

scopedresource buildTlas(reshade::api::command_list *cmdlist, reshade::api::command_queue *cmdqueue, const TlasBuildDesc &desc, ScratchBuffer &scratch_buffer)
{
	PROFILE_SCOPE("buildTlas");
	device *device12 = cmdlist->get_device();

	rt_build_acceleration_structure_inputs inputs = {};
	inputs.descs_layout = rt_elements_layout::array;
	inputs.flags = rt_acceleration_structure_build_flags::prefer_fast_trace;
	inputs.desc_count = desc.instances.size();
	inputs.type = rt_acceleration_structure_type::top_level;

	rt_acceleration_structure_prebuild_info info = {};
	device12->get_rt_acceleration_structure_prebuild_info(&inputs, &info);

	// Create the buffers. They need to support UAV, and since we are going to immediately use them, we create them with an unordered-access state
	const resource scratch = scratch_buffer.get(device12, info.scratch_data_size_in_bytes);
	scopedresource bvh = allocateUAVBuffer(device12, info.result_data_max_size_in_bytes, resource_usage::acceleration_structure);

	const uint32_t instancesSizeBytes = sizeof(rt_instance_desc) * desc.instances.size();
	resource instances;
	device12->create_resource(
		resource_desc(instancesSizeBytes, memory_heap::cpu_to_gpu, resource_usage::shader_resource),
		nullptr, resource_usage::cpu_access, &instances);

	// schedule buffer for deletion
	scopedresource instancelifetime(device12, instances);

	rt_build_acceleration_structure_desc asDesc = {};
	asDesc.inputs = inputs;
	asDesc.inputs.instances.instance_descs = desc.instances.data();
	asDesc.inputs.instances.instances_buffer = { .buffer = instances };
	asDesc.dest_data = { .buffer = bvh.handle()};
	asDesc.scratch_data = { .buffer = scratch };

	cmdlist->build_acceleration_structure(&asDesc, 0, nullptr);

	// We need to insert a UAV barrier before using the acceleration structures in a raytracing operation
	cmdlist->barrier(bvh.handle(), resource_usage::unordered_access, resource_usage::unordered_access);
	cmdlist->barrier(scratch, resource_usage::unordered_access, resource_usage::unordered_access);

	return bvh;
}

resource lock_resource(reshade::api::device *device9, reshade::api::command_queue *cmdqueue12, reshade::api::resource d3d9resource)
{
	Direct3DDevice9On12 *d3d9on12 = ((Direct3DDevice9 *)device9)->_d3d9on12_device;
	return getd3d12resource(d3d9on12, cmdqueue12, d3d9resource);
}

void unlock_resource(reshade::api::device *device9, uint64_t signal, ID3D12Fence *fence, reshade::api::resource d3d9resource)
{
	Direct3DDevice9On12 *d3d9on12 = ((Direct3DDevice9 *)device9)->_d3d9on12_device;
	returnd3d12resource(d3d9on12, signal, fence, d3d9resource);
}

