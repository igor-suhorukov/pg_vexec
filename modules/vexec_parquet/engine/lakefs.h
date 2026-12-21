// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "engine.h"
#include <string>

namespace vpq
{
std::string lakefs_resolve(const vpq_lakefs &api, const std::string &repo, const std::string &ref);
}
