#pragma once

#include "image_codec.h"

#include <expected>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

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

/// Workers for the codecs in tests.
[[nodiscard]] inline core::ThreadPool & ioPool()
{
	static core::ThreadPool pool(2);
	return pool;
}

/// Starts an operation with @p start(callback) and waits for its value; rethrows the exception it fails with.
template <typename T, typename Start> T await(Start && start)
{
	std::promise<core::Result<T>> done;
	const core::Task task = start([&done](core::Result<T> result) { done.set_value(std::move(result)); });
	core::Result<T> result = done.get_future().get();
	if (!result)
		std::rethrow_exception(result.error());
	if constexpr (!std::is_void_v<T>)
		return std::move(*result);
}

[[nodiscard]] inline core::ImageDocument decodeNow(const std::filesystem::path & path,
                                                   std::optional<core::ImageRegion> region = std::nullopt)
{
	return await<core::ImageDocument>([&](io::ImageCodec::DecodeCallback onDone)
	                                  { return io::ImageCodec::decode(ioPool(), path, region, std::move(onDone)); });
}

inline void encodeNow(const std::filesystem::path & path, const core::ImageDocument & doc, io::ExportFormat format,
                      const io::ExportSettings & settings)
{
	await<void>(
	    [&](io::ImageCodec::EncodeCallback onDone)
	    {
		    return io::ImageCodec::encode(ioPool(), path, std::make_shared<const core::ImageDocument>(doc), format,
			                              settings, std::move(onDone));
	    });
}

[[nodiscard]] inline std::expected<core::ImageDocument, std::string>
decodeFile(const std::filesystem::path & path, std::optional<core::ImageRegion> region = std::nullopt)
{
	return catchClonaError([&] { return decodeNow(path, region); });
}

[[nodiscard]] inline std::expected<void, std::string> encodeFile(const std::filesystem::path & path,
                                                                 const core::ImageDocument & doc,
                                                                 io::ExportFormat format,
                                                                 const io::ExportSettings & settings)
{
	return catchClonaError([&] { encodeNow(path, doc, format, settings); });
}

} // namespace clona::test_helpers
