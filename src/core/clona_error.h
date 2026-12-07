#pragma once

#include <exception>
#include <string>
#include <utility>

namespace clona::core
{

/// Base of the exceptions the Clona libraries throw. Each library derives its own classes, so callers catch at the
/// level of detail they can handle.
class ClonaError : public std::exception
{
public:
	~ClonaError() override = 0;

	[[nodiscard]] const char * what() const noexcept override { return m_message.c_str(); }

protected:
	explicit ClonaError(std::string message) : m_message(std::move(message)) {}

private:
	std::string m_message;
};

inline ClonaError::~ClonaError() = default;

} // namespace clona::core
