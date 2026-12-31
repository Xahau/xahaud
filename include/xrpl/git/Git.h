#pragma once

#include <string>

namespace ripple::git {

std::string const&
getCommitHash();

std::string const&
getBuildBranch();

}  // namespace ripple::git
