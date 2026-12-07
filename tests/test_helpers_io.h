#pragma once

#include "image_codec.h"

#include <expected>
#include <filesystem>
#include <string>
#include <type_traits>

namespace clona::test_helpers
{

/// The result of @p call, or the message of the Clona error it throws, for tests to report.
template <typename F>
[[nodiscard]] auto catchClonaError(F && call) -> std::expected<std::invoke_result_t<F>, std::string>
{
	try
	{
		if constexpr (std::is_void_v<std::invoke_result_t<F>>)
		{
			call();
			return {};
		}
		else
		{
			return call();
		}
	}
	catch (const core::ClonaError & e)
	{
		return std::unexpected(std::string(e.what()));
	}
}

[[nodiscard]] inline std::expected<io::ImageProbeInfo, std::string> probeFile(const std::filesystem::path & path)
{
	return catchClonaError([&] { return io::ImageCodec::probe(path); });
}

[[nodiscard]] inline std::expected<core::ImageDocument, std::string>
decodeFile(const std::filesystem::path & path, int maxDimension = 0, bool decodeGainMap = false)
{
	return catchClonaError([&] { return io::ImageCodec::decode(path, maxDimension, decodeGainMap); });
}

[[nodiscard]] inline std::expected<void, std::string>
encodeFile(const std::filesystem::path & path, const core::ImageDocument & doc, io::ExportFormat format,
           const io::ExportSettings & settings, const io::EncodeMetadataOptions & metaOpts = {})
{
	return catchClonaError([&] { io::ImageCodec::encode(path, doc, format, settings, metaOpts); });
}

} // namespace clona::test_helpers
