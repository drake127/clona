#pragma once

#include <exception>
#include <string>
#include <utility>

namespace clona::core
{

/// Base of the exceptions the Clona libraries throw. Each library derives its own classes, so callers catch at the
/// level of detail they can handle.
class clona_error : public std::exception
{
public:
	~clona_error() override = 0;

	[[nodiscard]] const char * what() const noexcept override { return message_.c_str(); }

protected:
	explicit clona_error(std::string message) : message_(std::move(message)) {}

private:
	std::string message_;
};

inline clona_error::~clona_error() = default;

} // namespace clona::core
