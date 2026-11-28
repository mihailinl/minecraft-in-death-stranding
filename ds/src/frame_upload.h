#pragma once
#include <reshade.hpp>
#include <cstdint>
#include <cstring>

namespace frame_upload
{
	using namespace reshade::api;
	enum class Result { queued, busy, stale, unavailable };

	// Three reusable D3D12 upload buffers. A slot may only be overwritten after its
	// GPU fence completes; saturation drops an export, never stalls the game.
	class Ring
	{
		struct Slot
		{
			resource buffer{0};
			uint8_t *mapped = nullptr;
			uint64_t pending = 0;
		};
		Slot slots_[3]{};
		fence fence_{0};
		uint64_t serial_ = 0;
		bool failed_ = false;

	public:
		// The caller must drain the queue before resetting (also before destroying
		// destination textures on resize). No steady-state CPU waits are needed.
		void reset(device *dev)
		{
			for (Slot &slot : slots_)
			{
				if (slot.mapped)
					dev->unmap_buffer_region(slot.buffer);
				if (slot.buffer.handle)
					dev->destroy_resource(slot.buffer);
				slot = {};
			}
			if (fence_.handle)
				dev->destroy_fence(fence_);
			fence_ = {0};
			serial_ = 0;
			failed_ = false;
		}

		template <typename Validate>
		Result upload(device *dev, command_queue *queue, const resource (&textures)[3],
			uint32_t w, uint32_t h, const uint8_t *pixels, Validate validate)
		{
			if (failed_ || dev->get_api() != device_api::d3d12 ||
				!dev->check_capability(device_caps::copy_buffer_to_texture))
				return Result::unavailable;
			command_list *cmd = queue->get_immediate_command_list();
			if (!cmd)
				return Result::unavailable;
			if (!fence_.handle && !dev->create_fence(0, fence_flags::none, &fence_))
			{
				failed_ = true;
				return Result::unavailable;
			}
			const uint64_t completed = dev->get_completed_fence_value(fence_);
			Slot *available = nullptr;
			for (Slot &slot : slots_)
				if (slot.pending <= completed)
				{
					available = &slot;
					break;
				}
			if (!available)
				return Result::busy;
			Slot &slot = *available;
			// D3D12 texture footprints: rows align to 256 B, layer offsets to 512 B.
			const uint64_t row = (uint64_t(w) * 4 + 255) & ~uint64_t(255);
			const uint64_t stride = (row * h + 511) & ~uint64_t(511);
			if (!slot.buffer.handle)
			{
				void *mapped = nullptr;
				if (!dev->create_resource(resource_desc(stride * 3, memory_heap::upload, resource_usage::copy_source),
					nullptr, resource_usage::cpu_access, &slot.buffer) ||
					!dev->map_buffer_region(slot.buffer, 0, stride * 3, map_access::write_only, &mapped))
				{
					failed_ = true;
					return Result::unavailable;
				}
				slot.mapped = static_cast<uint8_t *>(mapped);
			}
			for (unsigned layer = 0; layer < 3; ++layer)
				for (uint32_t y = 0; y < h; ++y)
					std::memcpy(slot.mapped + stride * layer + row * y,
						pixels + (uint64_t(layer) * h + y) * w * 4, size_t(w) * 4);
			// Validate the shared-memory seqlock BEFORE modifying GPU textures.
			if (!validate())
				return Result::stale;
			const resource_usage from[3] = {resource_usage::shader_resource, resource_usage::shader_resource, resource_usage::shader_resource};
			const resource_usage to[3] = {resource_usage::copy_dest, resource_usage::copy_dest, resource_usage::copy_dest};
			cmd->barrier(3, textures, from, to);
			for (unsigned layer = 0; layer < 3; ++layer)
				cmd->copy_buffer_to_texture(slot.buffer, stride * layer, uint32_t(row / 4), h, textures[layer], 0);
			cmd->barrier(3, textures, to, from);
			// A queue signal must follow submission, not merely command recording.
			queue->flush_immediate_command_list();
			slot.pending = ++serial_;
			if (!queue->signal(fence_, serial_))
			{
				// Copies may already be in flight. Drain once before fallback/reuse.
				queue->wait_idle();
				failed_ = true;
			}
			return Result::queued;
		}
	};
}
