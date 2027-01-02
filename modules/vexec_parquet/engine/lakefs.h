// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
#pragma once

#include "engine.h"
#include <string>

namespace vpq
{
std::string lakefs_run(const vpq_lakefs &api, vpq_lakefs_op op, const std::string &repo,
					   const std::string &first, const std::string &second, const char *after,
					   int parent, bool *uncertain);
std::string lakefs_resolve(const vpq_lakefs &api, const std::string &repo, const std::string &ref);
}
