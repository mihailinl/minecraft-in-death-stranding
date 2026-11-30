#pragma once
// Deliberately small recording fake for frame_upload.h (not a GPU emulator).
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>
namespace reshade::api
{
	struct resource { uint64_t handle; };
	struct fence { uint64_t handle; };
	enum class device_api { d3d12, other };
	enum class device_caps { copy_buffer_to_texture };
	enum class memory_heap { upload };
	enum class resource_usage { copy_source, cpu_access, shader_resource, copy_dest };
	enum class map_access { write_only };
	enum class fence_flags { none };
	struct resource_desc
	{
		uint64_t size;
		resource_desc(uint64_t n, memory_heap, resource_usage) : size(n) {}
	};
	struct device
	{
		device_api api = device_api::d3d12;
		bool capability = true, failCreate = false, failMap = false, failFence = false;
		uint64_t completed = 0, next = 1;
		std::map<uint64_t, std::vector<uint8_t>> buffers;
		device_api get_api() { return api; }
		bool check_capability(device_caps) { return capability; }
		bool create_fence(uint64_t, fence_flags, fence *out)
		{
			*out = {failFence ? 0u : 1u};
			return !failFence;
		}
		void destroy_fence(fence) {}
		uint64_t get_completed_fence_value(fence) { return completed; }
		bool create_resource(resource_desc desc, const void *, resource_usage, resource *out)
		{
			if (failCreate) return false;
			*out = {next++};
			buffers[out->handle].resize(size_t(desc.size), 0xcd);
			return true;
		}
		bool map_buffer_region(resource r, uint64_t, uint64_t, map_access, void **out)
		{
			if (failMap) return false;
			*out = buffers.at(r.handle).data();
			return true;
		}
		void unmap_buffer_region(resource) {}
		void destroy_resource(resource r) { buffers.erase(r.handle); }
	};
	struct command_list
	{
		struct Copy { resource source, dest; uint64_t offset; uint32_t row, height; };
		std::vector<Copy> copies;
		unsigned barriers = 0;
		void barrier(uint32_t count, const resource *, const resource_usage *from, const resource_usage *to)
		{
			assert(count == 3 && from[0] != to[0]);
			++barriers;
		}
		void copy_buffer_to_texture(resource src, uint64_t offset, uint32_t row, uint32_t h, resource dst, uint32_t sub)
		{
			assert(sub == 0 && offset % 512 == 0 && row % 64 == 0);
			copies.push_back({src, dst, offset, row, h});
		}
	};
	struct command_queue
	{
		command_list cmd;
		bool failSignal = false, noList = false;
		unsigned flushes = 0, signals = 0, waits = 0;
		command_list *get_immediate_command_list() { return noList ? nullptr : &cmd; }
		void flush_immediate_command_list() { ++flushes; }
		bool signal(fence, uint64_t) { assert(flushes == ++signals); return !failSignal; }
		void wait_idle() { ++waits; }
	};
}
