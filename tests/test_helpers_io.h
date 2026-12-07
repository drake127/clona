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
[[nodiscard]] auto catch_clona_error(F && call) -> std::expected<std::invoke_result_t<F>, std::string>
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
	catch (const core::clona_error & e)
	{
		return std::unexpected(std::string(e.what()));
	}
}

/// Workers for the codecs in tests.
[[nodiscard]] inline core::thread_pool & io_pool()
{
	static core::thread_pool pool(2);
	return pool;
}

/// Starts an operation with @p start(callback) and waits for its value; rethrows the exception it fails with.
template <typename T, typename Start> T await(Start && start)
{
	std::promise<core::result<T>> done;
	const core::task task = start([&done](core::result<T> result) { done.set_value(std::move(result)); });
	core::result<T> result = done.get_future().get();
	if (!result)
		std::rethrow_exception(result.error());
	if constexpr (!std::is_void_v<T>)
		return std::move(*result);
}

[[nodiscard]] inline core::image_document decode_now(const std::filesystem::path & path,
                                                     std::optional<core::image_region> region = std::nullopt)
{
	return *await<std::shared_ptr<const core::image_document>>(
	    [&](io::decode_callback on_done) { return io::decode(io_pool(), path, region, std::move(on_done)); });
}

inline void encode_now(const std::filesystem::path & path, const core::image_document & doc, io::export_format format,
                       const io::export_settings & settings)
{
	await<void>(
	    [&](io::encode_callback on_done)
	    {
		    return io::encode(io_pool(), path, std::make_shared<const core::image_document>(doc), format, settings,
			                  std::move(on_done));
	    });
}

[[nodiscard]] inline std::expected<core::image_document, std::string>
decode_file(const std::filesystem::path & path, std::optional<core::image_region> region = std::nullopt)
{
	return catch_clona_error([&] { return decode_now(path, region); });
}

[[nodiscard]] inline std::expected<void, std::string> encode_file(const std::filesystem::path & path,
                                                                  const core::image_document & doc,
                                                                  io::export_format format,
                                                                  const io::export_settings & settings)
{
	return catch_clona_error([&] { encode_now(path, doc, format, settings); });
}

} // namespace clona::test_helpers
