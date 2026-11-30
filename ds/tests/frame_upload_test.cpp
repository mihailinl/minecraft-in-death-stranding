#include "../src/frame_upload.h"
#include <iostream>

using namespace reshade::api;
using frame_upload::Result;

int main()
{
	const resource textures[3] = {{101}, {102}, {103}};
	auto valid = [] { return true; };
	// Odd widths/heights exercise row padding and 512-byte layer alignment.
	for (const uint32_t w : {1u, 63u, 64u, 65u, 1920u, 1921u})
	{
		const uint32_t h = 3;
		device dev;
		command_queue queue;
		frame_upload::Ring ring;
		std::vector<uint8_t> pixels(size_t(w) * h * 12);
		for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = uint8_t(i * 17);
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), valid) == Result::queued);
		assert(queue.cmd.copies.size() == 3 && queue.cmd.barriers == 2 && queue.waits == 0);
		for (unsigned layer = 0; layer < 3; ++layer)
		{
			const auto &copy = queue.cmd.copies[layer];
			const auto &buffer = dev.buffers.at(copy.source.handle);
			assert(copy.dest.handle == textures[layer].handle);
			for (unsigned y = 0; y < h; ++y)
				assert(std::memcmp(buffer.data() + copy.offset + size_t(copy.row) * 4 * y,
					pixels.data() + (size_t(layer) * h + y) * w * 4, size_t(w) * 4) == 0);
		}
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), valid) == Result::queued);
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), valid) == Result::queued);
		const auto before = dev.buffers;
		std::fill(pixels.begin(), pixels.end(), uint8_t(42));
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), valid) == Result::busy);
		assert(dev.buffers == before && queue.waits == 0 && queue.signals == 3);
		dev.completed = 1; // only the first slot can be reused
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), valid) == Result::queued);
		assert(dev.buffers.size() == 3 && queue.cmd.copies[9].source.handle == 1);
		dev.completed = 4;
		assert(ring.upload(&dev, &queue, textures, w, h, pixels.data(), [] { return false; }) == Result::stale);
		assert(queue.cmd.copies.size() == 12 && queue.signals == 4);
		queue.wait_idle();
		ring.reset(&dev);
		assert(dev.buffers.empty());
	}
	for (unsigned failure = 0; failure < 6; ++failure)
	{
		device dev;
		command_queue queue;
		frame_upload::Ring ring;
		uint8_t pixels[12]{};
		dev.failCreate = failure == 0;
		dev.failMap = failure == 1;
		dev.failFence = failure == 2;
		dev.api = failure == 3 ? device_api::other : device_api::d3d12;
		queue.noList = failure == 4;
		queue.failSignal = failure == 5;
		assert(ring.upload(&dev, &queue, textures, 1, 1, pixels, valid) ==
			(failure == 5 ? Result::queued : Result::unavailable));
		assert(queue.waits == (failure == 5 ? 1u : 0u));
		if (failure == 5)
			assert(ring.upload(&dev, &queue, textures, 1, 1, pixels, valid) == Result::unavailable);
		queue.wait_idle();
		ring.reset(&dev);
		assert(dev.buffers.empty());
	}
	std::cout << "frame upload: layout, fences, saturation, stale frames, fallback and cleanup passed\n";
}
