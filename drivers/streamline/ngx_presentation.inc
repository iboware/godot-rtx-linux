// Linux Vulkan integration for the NVIDIA low latency driver extension and NGX DLSS-G.
// Only one window and a single presentation queue are supported in this opt-in path.
// This file shares the NGX instance and resource conversion helpers with streamline_ngx.cpp.
namespace NGXPresentation {
namespace {
bool enabled(const char *p_name) {
	const char *v = getenv(p_name);
	return v && strcmp(v, "1") == 0;
}

enum class Mode { OFF, LATENCY, GENERATION };

bool runtime_modes() {
	static const bool allow = enabled("GODOT_NGX_RUNTIME_MODES");
	return allow;
}

// Keep the requested mode across swapchain recreation. Access under present_mutex.
Mode &selected_mode() {
	static Mode mode = enabled("GODOT_NGX_FRAME_GENERATION") ? Mode::GENERATION :
			(enabled("GODOT_NGX_REFLEX") ? Mode::LATENCY : Mode::OFF);
	return mode;
}

const char *mode_name(Mode p_mode) {
	return p_mode == Mode::GENERATION ? "2x" : (p_mode == Mode::LATENCY ? "latency" : "off");
}

struct SurfaceImage {
	VkImage image = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct Slot {
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence complete = VK_NULL_HANDLE;
	VkSemaphore acquired = VK_NULL_HANDLE;
	// Indexed by the image being presented, independently of the command slot.
	VkSemaphore ready = VK_NULL_HANDLE;
};

struct Presentation {
	VkDevice device = VK_NULL_HANDLE;
	VkSwapchainKHR chain = VK_NULL_HANDLE;
	VkExtent2D size = {};
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkSemaphore timeline = VK_NULL_HANDLE;
	uint64_t frame = 1;
	uint64_t last_present = 0;
	uint64_t sleeps = 0;
	uint64_t rendered = 0;
	uint64_t generated = 0;
	bool can_generate = false;
	bool change_pending = false;
	uint64_t skipped = 0;
	uint64_t evaluated = 0;
	bool active = false;
	bool generation = false;
	bool metering = false;
	bool tagged = false;
	bool reset = true;
	SurfaceImage color, intermediate;
	Slot slots[16];
	NVSDK_NGX_Resource_VK depth = {};
	NVSDK_NGX_Resource_VK motion = {};
	NVSDK_NGX_DLSSG_Opt_Eval_Params params = {};
	NVSDK_NGX_Handle *feature = nullptr;
	NVSDK_NGX_Parameter *parameters = nullptr;
} state;
Mutex present_mutex;

void latency_marker(VkLatencyMarkerNV p_marker) {
	VkSetLatencyMarkerInfoNV info = {};
	info.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
	info.presentID = state.frame;
	info.marker = p_marker;
	vkSetLatencyMarkerNV(state.device, state.chain, &info);
}

void disable_latency() {
	// Some Linux drivers dereference a null mode pointer during teardown.
	VkLatencySleepModeInfoNV off = {};
	off.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
	vkSetLatencySleepModeNV(state.device, state.chain, &off);
}

// Switch on the next frame before any sleep, input or submission markers.
// Keep the NGX feature and in-flight resources alive until swapchain teardown.
void apply_mode() {
	state.change_pending = false;
	const Mode mode = selected_mode();
	const bool use_latency = mode != Mode::OFF;
	if (use_latency != state.active) {
		VkLatencySleepModeInfoNV info = {};
		info.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
		info.lowLatencyMode = use_latency ? VK_TRUE : VK_FALSE;
		if (vkSetLatencySleepModeNV(state.device, state.chain, &info) != VK_SUCCESS) {
			WARN_PRINT("NV low latency mode change rejected by driver.");
			return;
		}
		state.active = use_latency;
	}
	state.generation = mode == Mode::GENERATION && state.can_generate;
	state.tagged = false;
	state.reset = true;
	print_verbose(vformat("NV presentation mode %s, latency %d, generation %d.", mode_name(mode), int(state.active), int(state.generation)));
}

void report_timings() {
	if (!vkGetLatencyTimingsNV) {
		return;
	}
	VkLatencyTimingsFrameReportNV items[64] = {};
	for (auto &item : items) {
		item.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
	}
	VkGetLatencyMarkerInfoNV info = {};
	info.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV;
	info.pTimings = items;
	info.timingCount = 64;
	vkGetLatencyTimingsNV(state.device, state.chain, &info);
	uint32_t complete = 0;
	uint64_t duration = 0;
	for (const auto &item : items) {
		if (item.simStartTimeUs && item.gpuRenderEndTimeUs > item.simStartTimeUs && item.presentEndTimeUs) {
			duration += item.gpuRenderEndTimeUs - item.simStartTimeUs;
			complete++;
		}
	}
	print_verbose(vformat("NV latency: complete driver reports %d, mean simulation to GPU end %d us.", complete, complete ? duration / complete : 0));
}

bool alloc_image(SurfaceImage &r_img) {
	VkImageCreateInfo ci = {};
	ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ci.imageType = VK_IMAGE_TYPE_2D;
	ci.format = VK_FORMAT_R8G8B8A8_UNORM;
	ci.extent = { state.size.width, state.size.height, 1 };
	ci.mipLevels = ci.arrayLayers = 1;
	ci.samples = VK_SAMPLE_COUNT_1_BIT;
	ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
	if (vkCreateImage(state.device, &ci, nullptr, &r_img.image) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(state.device, r_img.image, &req);
	VkPhysicalDeviceMemoryProperties mem;
	vkGetPhysicalDeviceMemoryProperties(ngx.physical_device, &mem);
	uint32_t type = 0;
	for (; type < mem.memoryTypeCount; ++type) {
		if ((req.memoryTypeBits & (1u << type)) && (mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
			break;
		}
	}
	VkMemoryAllocateInfo ai = {};
	ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = type;
	if (type == mem.memoryTypeCount || vkAllocateMemory(state.device, &ai, nullptr, &r_img.memory) != VK_SUCCESS ||
			vkBindImageMemory(state.device, r_img.image, r_img.memory, 0) != VK_SUCCESS) {
		return false;
	}
	VkImageViewCreateInfo vi = {};
	vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	vi.image = r_img.image;
	vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vi.format = ci.format;
	vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	return vkCreateImageView(state.device, &vi, nullptr, &r_img.view) == VK_SUCCESS;
}

bool initialize_slots(unsigned p_count, uint32_t p_family) {
	int available = 0;
	if (!ngx.is_initialized || !ngx.capability_parameters ||
			NVSDK_NGX_FAILED(ngx.capability_parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available)) || !available ||
			NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_AllocateParameters(&state.parameters)) ||
			!alloc_image(state.color) || !alloc_image(state.intermediate)) {
		return false;
	}
	VkSemaphoreCreateInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkFenceCreateInfo fi = {};
	fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	VkCommandPoolCreateInfo pi = {};
	pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	pi.queueFamilyIndex = p_family;
	for (unsigned i = 0; i < p_count; ++i) {
		Slot &s = state.slots[i];
		if (vkCreateSemaphore(state.device, &si, nullptr, &s.ready) != VK_SUCCESS ||
				vkCreateSemaphore(state.device, &si, nullptr, &s.acquired) != VK_SUCCESS ||
				vkCreateFence(state.device, &fi, nullptr, &s.complete) != VK_SUCCESS ||
				vkCreateCommandPool(state.device, &pi, nullptr, &s.pool) != VK_SUCCESS) {
			return false;
		}
		VkCommandBufferAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		ai.commandPool = s.pool;
		ai.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(state.device, &ai, &s.cmd) != VK_SUCCESS) {
			return false;
		}
	}
	return true;
}

void barrier(VkCommandBuffer p_cmd, VkImage p_img, VkImageLayout p_old, VkImageLayout p_new) {
	VkImageMemoryBarrier b = {};
	b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	b.srcAccessMask = p_old == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.oldLayout = p_old;
	b.newLayout = p_new;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = p_img;
	b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	vkCmdPipelineBarrier(p_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void blit(VkCommandBuffer p_cmd, VkImage p_from, VkImage p_to) {
	VkImageBlit region = {};
	region.srcOffsets[1] = region.dstOffsets[1] = { int32_t(state.size.width), int32_t(state.size.height), 1 };
	region.srcSubresource = region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	vkCmdBlitImage(p_cmd, p_from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p_to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
}

NVSDK_NGX_Resource_VK resource(const SurfaceImage &p_image, bool p_write) {
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	return NVSDK_NGX_Create_ImageView_Resource_VK(p_image.view, p_image.image, range, VK_FORMAT_R8G8B8A8_UNORM, state.size.width, state.size.height, p_write);
}

#ifdef DEBUG_ENABLED
// Debug builds can read a pair of adjacent inputs and their intermediate image
// before presentation. The normal presentation path has no CPU readbacks.
struct FrameAudit {
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkDeviceSize bytes = 0;
	uint64_t frame = 0;
	bool pending = false;
	void record(VkCommandBuffer p_cmd) {
		static const bool audit = enabled("GODOT_NGX_CAPTURE_PAIR");
		if (!audit || (state.evaluated != 109 && state.evaluated != 110)) {
			return;
		}
		frame = state.evaluated;
		bytes = VkDeviceSize(state.size.width) * state.size.height * 4;
		VkBufferCreateInfo bi = {};
		bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bi.size = bytes * 2;
		bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		if (vkCreateBuffer(state.device, &bi, nullptr, &buffer) != VK_SUCCESS) {
			return;
		}
		VkMemoryRequirements req;
		vkGetBufferMemoryRequirements(state.device, buffer, &req);
		VkPhysicalDeviceMemoryProperties mem;
		vkGetPhysicalDeviceMemoryProperties(ngx.physical_device, &mem);
		const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		uint32_t i = 0;
		for (; i < mem.memoryTypeCount; ++i) {
			if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & flags) == flags) {
				break;
			}
		}
		VkMemoryAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		ai.memoryTypeIndex = i;
		ai.allocationSize = req.size;
		if (i == mem.memoryTypeCount || vkAllocateMemory(state.device, &ai, nullptr, &memory) != VK_SUCCESS ||
				vkBindBufferMemory(state.device, buffer, memory, 0) != VK_SUCCESS) {
			return;
		}
		barrier(p_cmd, state.color.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkBufferImageCopy copy = {};
		copy.imageExtent = { state.size.width, state.size.height, 1 };
		copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		vkCmdCopyImageToBuffer(p_cmd, state.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
		copy.bufferOffset = bytes;
		vkCmdCopyImageToBuffer(p_cmd, state.intermediate.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
		pending = true;
	}
	void read(VkFence p_completion) {
		if (!pending || vkWaitForFences(state.device, 1, &p_completion, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
			return;
		}
		void *mapped = nullptr;
		if (vkMapMemory(state.device, memory, 0, bytes * 2, 0, &mapped) != VK_SUCCESS) {
			return;
		}
		for (int i = 0; i < 2; ++i) {
			Vector<uint8_t> pixels;
			pixels.resize(bytes);
			memcpy(pixels.ptrw(), static_cast<uint8_t *>(mapped) + i * bytes, bytes);
			auto image = Image::create_from_data(state.size.width, state.size.height, false, Image::FORMAT_RGBA8, pixels);
			image->convert(Image::FORMAT_RGB8);
			const String path = vformat("user://ngx-%d-%s.png", frame, i ? "interpolated" : "real");
			if (image->save_png(path) == OK) {
				print_line("NGX audit: " + path);
			}
		}
		vkUnmapMemory(state.device, memory);
	}
	~FrameAudit() {
		if (buffer) {
			vkDestroyBuffer(state.device, buffer, nullptr);
			vkFreeMemory(state.device, memory, nullptr);
		}
	}
};
#endif

bool evaluate(VkCommandBuffer p_cmd, VkImage p_real) {
	if (!state.feature) {
		NVSDK_NGX_DLSSG_Create_Params c = {};
		c.Width = state.size.width;
		c.Height = state.size.height;
		c.NativeBackbufferFormat = VK_FORMAT_R8G8B8A8_UNORM;
		c.RenderWidth = state.params.mvecsSubrectSize.Width;
		c.RenderHeight = state.params.mvecsSubrectSize.Height;
		NVSDK_NGX_Result result = NGX_VK_CREATE_DLSSG(p_cmd, 1, 1, &state.feature, state.parameters, &c);
		if (NVSDK_NGX_FAILED(result)) {
			WARN_PRINT("DLSS-G creation failed: " + describe_ngx_result(result));
			return false;
		}
	}
	barrier(p_cmd, p_real, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	barrier(p_cmd, state.color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	blit(p_cmd, p_real, state.color.image);
	barrier(p_cmd, p_real, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	barrier(p_cmd, state.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	barrier(p_cmd, state.intermediate.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
	auto color = resource(state.color, false);
	auto out = resource(state.intermediate, true);
	NVSDK_NGX_VK_DLSSG_Eval_Params in = {};
	in.pBackbuffer = &color;
	in.pMVecs = &state.motion;
	in.pDepth = &state.depth;
	in.pOutputInterpFrame = &out;
	state.params.reset |= state.reset;
	state.reset = false;
	auto result = NGX_VK_EVALUATE_DLSSG(p_cmd, state.feature, state.parameters, &in, &state.params);
	if (NVSDK_NGX_FAILED(result)) {
		WARN_PRINT("DLSS-G evaluation failed: " + describe_ngx_result(result));
		return false;
	}
	if (++state.evaluated == 1) {
		print_line(vformat("NGX: DLSS-G evaluated %dx%d with %dx%d motion vectors.", state.size.width, state.size.height, state.params.mvecsSubrectSize.Width, state.params.mvecsSubrectSize.Height));
	}
	barrier(p_cmd, state.intermediate.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	return true;
}
} // namespace

bool wants_generation() {
	static const bool generation = enabled("GODOT_NGX_FRAME_GENERATION");
	return runtime_modes() || generation;
}

bool requested() {
	static const bool reflex = enabled("GODOT_NGX_REFLEX");
	return reflex || wants_generation();
}

Dictionary get_stats() {
	MutexLock lock(present_mutex);
	Dictionary stats;
	stats["mode"] = mode_name(selected_mode());
	stats["available"] = state.chain != VK_NULL_HANDLE;
	stats["can_generate"] = state.can_generate;
	stats["pending"] = state.change_pending;
	stats["latency"] = state.active;
	stats["generation"] = state.generation;
	stats["rendered"] = int64_t(state.rendered);
	stats["generated"] = int64_t(state.generated);
	stats["skipped"] = int64_t(state.skipped);
	stats["evaluated"] = int64_t(state.evaluated);
	stats["sleeps"] = int64_t(state.sleeps);
	return stats;
}

bool set_mode(const String &p_mode) {
	MutexLock lock(present_mutex);
	if (!runtime_modes() || !state.chain || (p_mode != "off" && p_mode != "latency" && p_mode != "2x")) {
		return false;
	}
	if (p_mode == "2x" && !state.can_generate) {
		return false;
	}
	selected_mode() = p_mode == "2x" ? Mode::GENERATION : (p_mode == "latency" ? Mode::LATENCY : Mode::OFF);
	state.change_pending = true;
	return true;
}

void attach(VkDevice p_device, const VkSwapchainCreateInfoKHR &p_info, VkSwapchainKHR p_chain, bool p_metering) {
	MutexLock lock(present_mutex);
	if (state.chain || !vkSetLatencySleepModeNV || !vkLatencySleepNV || !vkSetLatencyMarkerNV || !vkWaitSemaphores) {
		return;
	}
	VkSemaphoreTypeCreateInfo type = {};
	type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	VkSemaphoreCreateInfo ci = {};
	ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	ci.pNext = &type;
	if (vkCreateSemaphore(p_device, &ci, nullptr, &state.timeline) != VK_SUCCESS) {
		return;
	}
	state.device = p_device;
	state.chain = p_chain;
	state.format = p_info.imageFormat;
	state.size = p_info.imageExtent;
	state.metering = p_metering;
	state.can_generate = wants_generation() && (p_info.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
			p_info.imageColorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
			(state.format == VK_FORMAT_B8G8R8A8_UNORM || state.format == VK_FORMAT_R8G8B8A8_UNORM);
	apply_mode();
	print_line(vformat("NV presentation: swapchain %dx%d, meter %d, latency %d, generation %d.", state.size.width, state.size.height, int(state.metering), int(state.active), int(state.generation)));
}

void detach(VkSwapchainKHR p_chain) {
	MutexLock lock(present_mutex);
	if (!state.chain || (p_chain && p_chain != state.chain)) {
		return;
	}
	print_verbose("NV presentation: closing swapchain.");
	VkDevice d = state.device;
	vkDeviceWaitIdle(d);
	if (state.active) {
		report_timings();
		disable_latency();
	}
	print_line(vformat("NV presentation: %d completed sleeps, %d DLSS-G evaluations, %d generated presents, %d skipped.", state.sleeps, state.evaluated, state.generated, state.skipped));
	if (state.feature) {
		NVSDK_NGX_VULKAN_ReleaseFeature(state.feature);
	}
	if (state.parameters) {
		NVSDK_NGX_VULKAN_DestroyParameters(state.parameters);
	}
	for (SurfaceImage *img : { &state.color, &state.intermediate }) {
		vkDestroyImageView(d, img->view, nullptr);
		vkDestroyImage(d, img->image, nullptr);
		vkFreeMemory(d, img->memory, nullptr);
	}
	for (Slot &s : state.slots) {
		vkDestroyCommandPool(d, s.pool, nullptr);
		vkDestroyFence(d, s.complete, nullptr);
		vkDestroySemaphore(d, s.acquired, nullptr);
		vkDestroySemaphore(d, s.ready, nullptr);
	}
	vkDestroySemaphore(d, state.timeline, nullptr);
	state = Presentation();
}

void marker(int p_event) {
	if (!requested()) {
		return;
	}
	MutexLock lock(present_mutex);
	if (p_event == STREAMLINE_MARKER_BEFORE_MESSAGE_LOOP && state.change_pending) {
		apply_mode();
	}
	if (!state.active) {
		return;
	}
	switch (p_event) {
		case STREAMLINE_MARKER_BEFORE_MESSAGE_LOOP: {
			++state.frame;
			VkLatencySleepInfoNV info = {};
			info.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
			info.signalSemaphore = state.timeline;
			info.value = state.frame;
			VkSemaphoreWaitInfo wait = {};
			wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
			wait.semaphoreCount = 1;
			wait.pSemaphores = &state.timeline;
			wait.pValues = &state.frame;
			if (vkLatencySleepNV(state.device, state.chain, &info) != VK_SUCCESS || vkWaitSemaphores(state.device, &wait, 1000000000) != VK_SUCCESS) {
				WARN_PRINT("NV latency sleep failed, disabling low latency and frame generation.");
				disable_latency();
				state.active = state.generation = false;
				return;
			}
			if (++state.sleeps == 1) {
				print_line("NV low latency: driver sleep and timeline wait completed.");
			}
			if (state.sleeps % 120 == 0) {
				print_verbose(vformat("NV presentation: %d completed sleeps, %d DLSS-G evaluations, %d generated presents, %d skipped.", state.sleeps, state.evaluated, state.generated, state.skipped));
				report_timings();
			}
			latency_marker(VK_LATENCY_MARKER_INPUT_SAMPLE_NV);
		} break;
		case STREAMLINE_MARKER_BEGIN_SIMULATION: latency_marker(VK_LATENCY_MARKER_SIMULATION_START_NV); break;
		case STREAMLINE_MARKER_END_SIMULATION: latency_marker(VK_LATENCY_MARKER_SIMULATION_END_NV); break;
		case STREAMLINE_MARKER_BEGIN_RENDER: latency_marker(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV); break;
		case STREAMLINE_MARKER_END_RENDER: latency_marker(VK_LATENCY_MARKER_RENDERSUBMIT_END_NV); break;
		case STREAMLINE_MARKER_BEGIN_PRESENT: latency_marker(VK_LATENCY_MARKER_PRESENT_START_NV); break;
		case STREAMLINE_MARKER_END_PRESENT: latency_marker(VK_LATENCY_MARKER_PRESENT_END_NV); break;
	}
}

uint64_t submit_id() {
	if (!requested()) {
		return 0;
	}
	MutexLock lock(present_mutex);
	return state.active ? state.frame : 0;
}

// DLSS-RR already tags these inputs as valid until presentation. Only consume
// them for the current swap. A raster frame or a missing tag resets history.
void tag(const sl::Constants &c, const sl::Resource &p_depth, const sl::Resource &p_motion) {
	if (!wants_generation()) {
		return;
	}
	MutexLock lock(present_mutex);
	if (!state.generation) {
		return;
	}
	state.depth = to_ngx_resource(p_depth, false);
	state.motion = to_ngx_resource(p_motion, false);
	auto &p = state.params;
	memcpy(p.cameraViewToClip, &c.cameraViewToClip, sizeof(p.cameraViewToClip));
	memcpy(p.clipToCameraView, &c.clipToCameraView, sizeof(p.clipToCameraView));
	memcpy(p.clipToLensClip, &c.clipToLensClip, sizeof(p.clipToLensClip));
	memcpy(p.clipToPrevClip, &c.clipToPrevClip, sizeof(p.clipToPrevClip));
	memcpy(p.prevClipToClip, &c.prevClipToClip, sizeof(p.prevClipToClip));
	memcpy(p.cameraPos, &c.cameraPos, sizeof(p.cameraPos));
	memcpy(p.cameraFwd, &c.cameraFwd, sizeof(p.cameraFwd));
	memcpy(p.cameraUp, &c.cameraUp, sizeof(p.cameraUp));
	memcpy(p.cameraRight, &c.cameraRight, sizeof(p.cameraRight));
	p.jitterOffset[0] = c.jitterOffset.x;
	p.jitterOffset[1] = c.jitterOffset.y;
	p.mvecScale[0] = c.mvecScale.x;
	p.mvecScale[1] = c.mvecScale.y;
	p.cameraNear = c.cameraNear;
	p.cameraFar = c.cameraFar;
	p.cameraFOV = c.cameraFOV;
	p.cameraAspectRatio = c.cameraAspectRatio;
	p.depthInverted = c.depthInverted == sl::Boolean::eTrue;
	p.cameraMotionIncluded = c.cameraMotionIncluded == sl::Boolean::eTrue;
	p.reset = c.reset == sl::Boolean::eTrue;
	p.orthoProjection = c.orthographicProjection == sl::Boolean::eTrue;
	p.motionVectorsDilated = c.motionVectorsDilated == sl::Boolean::eTrue;
	p.motionVectorsInvalidValue = -3.402823466e+38F;
	p.mvecsSubrectSize = { p_motion.width, p_motion.height };
	p.depthSubrectSize = { p_depth.width, p_depth.height };
	p.backbufferSubrectSize = p.outputInterpSubrectSize = { state.size.width, state.size.height };
	state.tagged = true;
}

VkResult present(VkQueue p_queue, uint32_t p_family, VkPresentInfoKHR &p_info, const VkImage *p_images, unsigned p_count, PFN_vkQueuePresentKHR p_present) {
	if (!requested()) {
		return p_present(p_queue, &p_info);
	}
	MutexLock lock(present_mutex);
	const bool tagged = state.tagged;
	state.tagged = false;
	if (p_info.swapchainCount != 1 || state.chain != p_info.pSwapchains[0]) {
		state.reset = true;
		return p_present(p_queue, &p_info);
	}
	// Count accepted presentations, including plain raster and fallback frames.
	// An interpolated presentation is counted separately and only on success.
	auto present_rendered = [&](const VkPresentInfoKHR &p_rendered) {
		const VkResult result = p_present(p_queue, &p_rendered);
		if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
			++state.rendered;
		}
		return result;
	};
	if (!state.active || state.frame <= state.last_present) {
		state.reset = true;
		return present_rendered(p_info);
	}
	state.last_present = state.frame;
	VkPresentIdKHR id = {};
	id.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
	id.pNext = p_info.pNext;
	id.swapchainCount = 1;
	id.pPresentIds = &state.last_present;
	VkPresentInfoKHR real = p_info;
	real.pNext = &id;
	if (!tagged || !state.generation || p_info.waitSemaphoreCount != 1 || p_count > 16) {
		state.reset = true;
		return present_rendered(real);
	}
	if (!state.parameters && !initialize_slots(p_count, p_family)) {
		WARN_PRINT("NGX: DLSS-G unavailable or initialization failed. Continuing with rendered frames.");
		state.generation = state.can_generate = false;
		return present_rendered(real);
	}
	const unsigned index = p_info.pImageIndices[0];
	Slot &s = state.slots[index];
	if (vkWaitForFences(state.device, 1, &s.complete, VK_TRUE, UINT64_MAX) != VK_SUCCESS ||
			vkResetCommandPool(state.device, s.pool, 0) != VK_SUCCESS) {
		return VK_ERROR_DEVICE_LOST;
	}
	VkCommandBufferBeginInfo begin = {};
	begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer(s.cmd, &begin) != VK_SUCCESS) {
		return VK_ERROR_DEVICE_LOST;
	}
	// The first evaluation seeds the history. Never display that as an extra frame.
	const bool seed = state.reset || state.params.reset;
	if (!evaluate(s.cmd, p_images[index])) {
		state.generation = state.can_generate = false;
		vkEndCommandBuffer(s.cmd);
		return present_rendered(real);
	}
#ifdef DEBUG_ENABLED
	FrameAudit audit;
	audit.record(s.cmd);
#endif
	uint32_t extra = 0;
	bool pair = false;
	if (!seed) {
		VkResult acquire = vkAcquireNextImageKHR(state.device, state.chain, 16666667, s.acquired, VK_NULL_HANDLE, &extra);
		pair = acquire == VK_SUCCESS || acquire == VK_SUBOPTIMAL_KHR;
		if (pair) {
			barrier(s.cmd, p_images[extra], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			blit(s.cmd, state.intermediate.image, p_images[extra]);
			barrier(s.cmd, p_images[extra], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
		} else {
			++state.skipped;
		}
	}
	if (vkEndCommandBuffer(s.cmd) != VK_SUCCESS || vkResetFences(state.device, 1, &s.complete) != VK_SUCCESS) {
		return VK_ERROR_DEVICE_LOST;
	}

	// Chain after Godot's submission. Each swapchain image has its own binary
	// present semaphore. Reuse starts only after WSI releases that image.
	VkSemaphore waits[] = { p_info.pWaitSemaphores[0], s.acquired };
	VkPipelineStageFlags stages[] = { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT };
	VkSemaphore signals[] = { s.ready, state.slots[extra].ready };
	VkSubmitInfo submit = {};
	submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit.waitSemaphoreCount = submit.signalSemaphoreCount = pair ? 2 : 1;
	submit.pWaitSemaphores = waits;
	submit.pWaitDstStageMask = stages;
	submit.pSignalSemaphores = signals;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &s.cmd;
	VkResult result = vkQueueSubmit(p_queue, 1, &submit, s.complete);
	if (result != VK_SUCCESS) {
		return result;
	}
#ifdef DEBUG_ENABLED
	audit.read(s.complete);
#endif
	real.pWaitSemaphores = &s.ready;
	if (pair) {
		VkSetPresentConfigNV pace = {};
		pace.sType = VK_STRUCTURE_TYPE_SET_PRESENT_CONFIG_NV;
		pace.numFramesPerBatch = 2;
		VkPresentInfoKHR interpolated = p_info;
		interpolated.pNext = state.metering ? &pace : nullptr;
		interpolated.pImageIndices = &extra;
		interpolated.pWaitSemaphores = &signals[1];
		interpolated.pResults = nullptr;
		result = p_present(p_queue, &interpolated);
		if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
			if (++state.generated == 1 || state.generated % 120 == 0) {
				print_line(vformat("NGX: DLSS-G generated presents %d, evaluations %d, present meter feedback %d.", state.generated, state.evaluated, pace.presentConfigFeedback));
			}
		} else if (result == VK_ERROR_DEVICE_LOST) {
			return result;
		}
	}
	return present_rendered(real);
}
} // namespace NGXPresentation
