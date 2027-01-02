// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// Included in the private context.cpp copy. Only there is ContextOwner complete.
bool SupportsFp64()
{
	VkPhysicalDeviceFeatures2 features{};
	features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	g_owner->api.vkGetPhysicalDeviceFeatures2(g_owner->physical, &features);
	return features.features.shaderFloat64;
}

static std::string ComponentName(VkComponentTypeKHR t)
{
	static const char *const types[] = {
		"f16", "f32", "f64", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64"
	};
	return static_cast<unsigned>(t) < sizeof(types) / sizeof(*types)
		? types[t] : std::to_string(t);
}

std::string ReadLimits(VxcCapabilities &caps)
{
	const auto &mem = g_owner->memory_properties;
	for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
	{
		const auto &type = mem.memoryTypes[i];
		if (!(type.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
			continue;
		const int64_t bytes = mem.memoryHeaps[type.heapIndex].size;
		caps.local_bytes = std::max(caps.local_bytes, bytes);
		if (type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
			caps.visible_bytes = std::max(caps.visible_bytes, bytes);
	}
	const auto &api = g_owner->api;
	auto query = api.vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR;
	auto gpu = g_owner->physical;
	uint32_t count = 0;
	if (!query || api.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr) != VK_SUCCESS)
		return {};
	std::vector<VkExtensionProperties> extensions(count);
	if (api.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, extensions.data()) != VK_SUCCESS ||
		std::none_of(extensions.begin(), extensions.end(), [](const auto &e) {
			return !std::strcmp(e.extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
		}))
		return {};
	if (query(gpu, &count, nullptr) != VK_SUCCESS || !count)
		return {};
	std::vector<VkCooperativeMatrixPropertiesKHR> shapes(count);
	for (auto &s : shapes)
		s.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
	if (query(gpu, &count, shapes.data()) != VK_SUCCESS)
		return {};
	std::string result;
	for (const auto &s : shapes)
	{
		result += std::to_string(s.MSize) + "x" + std::to_string(s.NSize) + "x" +
			std::to_string(s.KSize) + " " + ComponentName(s.AType) + "*" + ComponentName(s.BType) +
			"+" + ComponentName(s.CType) + "->" + ComponentName(s.ResultType) +
			(s.scope == VK_SCOPE_SUBGROUP_KHR ? " subgroup" : " scope=" + std::to_string(s.scope)) +
			(s.saturatingAccumulation ? " saturating" : "") + "\n";
	}
	return result;
}
