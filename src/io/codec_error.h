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
class FileError : public core::ClonaError
{
public:
	/// @p action says what failed, e.g. "Cannot read".
	FileError(std::string_view action, const std::filesystem::path & path, std::error_code code)
	    : ClonaError(std::format("{} {}: {}", action, path.string(), code.message())), m_path(path), m_code(code)
	{
	}

	[[nodiscard]] const std::filesystem::path & path() const noexcept { return m_path; }
	[[nodiscard]] std::error_code code() const noexcept { return m_code; }

private:
	std::filesystem::path m_path;
	std::error_code m_code;
};

/// An image could not be decoded, e.g. because its format is unknown. The decoder of each format throws its own
/// subclass.
class DecoderError : public core::ClonaError
{
public:
	explicit DecoderError(std::string message) : ClonaError(std::move(message)) {}
};

/// An image could not be encoded.
class EncoderError : public core::ClonaError
{
public:
	explicit EncoderError(std::string message) : ClonaError(std::move(message)) {}
};

/// libjpeg failed to decode a JPEG image.
class JpegError : public DecoderError
{
public:
	/// @p code is the libjpeg message code (J_MESSAGE_CODE).
	JpegError(std::string message, int code) : DecoderError(std::move(message)), m_code(code) {}

	[[nodiscard]] int code() const noexcept { return m_code; }

private:
	int m_code;
};

/// libjxl failed to decode a JPEG XL image.
class JxlError : public DecoderError
{
public:
	using DecoderError::DecoderError;
};

/// libavif failed to decode an AVIF image.
class AvifError : public DecoderError
{
public:
	/// @p result is the avifResult, AVIF_RESULT_OK (0) when the image itself is unusable.
	AvifError(std::string message, int result) : DecoderError(std::move(message)), m_result(result) {}

	[[nodiscard]] int result() const noexcept { return m_result; }

private:
	int m_result;
};

/// libheif failed to decode a HEIF image.
class HeifError : public DecoderError
{
public:
	/// @p code and @p subcode are the heif_error_code and heif_suberror_code, 0 when the image itself is unusable.
	HeifError(std::string message, int code, int subcode)
	    : DecoderError(std::move(message)), m_code(code), m_subcode(subcode)
	{
	}

	[[nodiscard]] int code() const noexcept { return m_code; }
	[[nodiscard]] int subcode() const noexcept { return m_subcode; }

private:
	int m_code;
	int m_subcode;
};

/// libpng failed to decode a PNG image.
class PngError : public DecoderError
{
public:
	using DecoderError::DecoderError;
};

/// libwebp failed to decode a WebP image.
class WebpError : public DecoderError
{
public:
	/// @p status is the VP8StatusCode, VP8_STATUS_OK (0) when the image itself is unusable.
	WebpError(std::string message, int status) : DecoderError(std::move(message)), m_status(status) {}

	[[nodiscard]] int status() const noexcept { return m_status; }

private:
	int m_status;
};

/// Qt SVG failed to load an SVG image.
class SvgError : public DecoderError
{
public:
	using DecoderError::DecoderError;
};

} // namespace clona::io
