#pragma once

#include "clona_error.h"

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace clona::io
{

/// A file could not be read or written.
class file_error : public core::clona_error
{
public:
	/// @p action says what failed, e.g. "Cannot read".
	file_error(std::string_view action, const std::filesystem::path & path, std::error_code code)
	    : clona_error(std::format("{} {}: {}", action, path.string(), code.message())), path_(path), code_(code)
	{
	}

	[[nodiscard]] const std::filesystem::path & path() const noexcept { return path_; }
	[[nodiscard]] std::error_code code() const noexcept { return code_; }

private:
	std::filesystem::path path_;
	std::error_code code_;
};

/// An image could not be decoded, e.g. because its format is unknown. The decoder of each format throws its own
/// subclass.
class decode_error : public core::clona_error
{
public:
	explicit decode_error(std::string message) : clona_error(std::move(message)) {}
};

/// An image could not be encoded.
class encode_error : public core::clona_error
{
public:
	explicit encode_error(std::string message) : clona_error(std::move(message)) {}
};

/// libjpeg failed to decode a JPEG image.
class jpeg_decode_error : public decode_error
{
public:
	/// @p code is the libjpeg message code (J_MESSAGE_CODE).
	jpeg_decode_error(std::string message, int code) : decode_error(std::move(message)), code_(code) {}

	[[nodiscard]] int code() const noexcept { return code_; }

private:
	int code_;
};

/// libjxl failed to decode a JPEG XL image.
class jxl_decode_error : public decode_error
{
public:
	using decode_error::decode_error;
};

/// libavif failed to decode an AVIF image.
class avif_decode_error : public decode_error
{
public:
	/// @p result is the avifResult, AVIF_RESULT_OK (0) when the image itself is unusable.
	avif_decode_error(std::string message, int result) : decode_error(std::move(message)), result_(result) {}

	[[nodiscard]] int result() const noexcept { return result_; }

private:
	int result_;
};

/// libheif failed to decode a HEIF image.
class heif_decode_error : public decode_error
{
public:
	/// @p code and @p subcode are the heif_error_code and heif_suberror_code, 0 when the image itself is unusable.
	heif_decode_error(std::string message, int code, int subcode)
	    : decode_error(std::move(message)), code_(code), subcode_(subcode)
	{
	}

	[[nodiscard]] int code() const noexcept { return code_; }
	[[nodiscard]] int subcode() const noexcept { return subcode_; }

private:
	int code_;
	int subcode_;
};

/// libpng failed to decode a PNG image.
class png_decode_error : public decode_error
{
public:
	using decode_error::decode_error;
};

/// libwebp failed to decode a WebP image.
class webp_decode_error : public decode_error
{
public:
	/// @p status is the VP8StatusCode, VP8_STATUS_OK (0) when the image itself is unusable.
	webp_decode_error(std::string message, int status) : decode_error(std::move(message)), status_(status) {}

	[[nodiscard]] int status() const noexcept { return status_; }

private:
	int status_;
};

/// Qt SVG failed to load an SVG image.
class svg_decode_error : public decode_error
{
public:
	using decode_error::decode_error;
};

} // namespace clona::io
