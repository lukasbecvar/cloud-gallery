#pragma once

#include <cstdint>
#include <string>

namespace cg
{
	class HostProvider;

	struct HostHealth
	{
		enum class State { Unknown, Live, Problem, Down };
		State state = State::Unknown;
		std::string detail;
		int ms = 0;
		int64_t at = 0;
		bool checking = false;
		bool bad() const { return state == State::Problem || state == State::Down; }
	};

	// fileUrl is a file already stored there, a second try follows retryMs after a failure
	HostHealth checkHost(HostProvider &host, const std::string &uploadUrl, const std::string &fileUrl, int retryMs = 3000);
}
