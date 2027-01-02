// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
// lakeFS repository references are resolved before listing Parquet objects.
// The API and the S3 gateway have independent endpoints and credentials.
#include "lakefs.h"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace
{
using Json = nlohmann::json;

void
require(bool ok, const char *message)
{
	if (!ok)
		throw std::runtime_error(message);
}

std::string
repository_url(const vpq_lakefs &api, const std::string &repo)
{
	std::string url(api.url);
	require((url.starts_with("https://") || url.starts_with("http://127.0.0.1:")) &&
			url.find_first_of("?#@\\\r\n") == std::string::npos,
			"set vexec_parquet.lakefs_api_url to an HTTPS endpoint including /api/v1");
	if (!url.ends_with('/'))
		url += '/';
	return url + "repositories/" + repo + '/';
}

void
check_repo(const std::string &repo)
{
	require(repo.size() >= 3 && repo.size() <= 63 && repo.front() != '-' &&
			repo.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos,
			"invalid lakeFS repository");
}

std::string
segment(const std::string &name)
{
	require(!name.empty() && name != "." && name != ".." && name.size() <= 1024 &&
			name.find_first_of("/\\\r\n") == std::string::npos, "invalid lakeFS reference");
	std::unique_ptr<char, decltype(&curl_free)> encoded(curl_easy_escape(nullptr, name.c_str(), 0), curl_free);
	require(encoded != nullptr, "cannot encode lakeFS reference");
	return encoded.get();
}

size_t
receive(char *data, size_t size, size_t n, void *arg) noexcept
{
	auto &body = *static_cast<std::string *>(arg);
	if (size != 1 || n > 8 * 1024 * 1024 - body.size())
		return 0;
	try
	{
		body.append(data, n);
		return n;
	}
	catch (...)
	{
		return 0;
	}
}

std::string
request(const vpq_lakefs &api, const std::string &url, const std::string &post = {},
		bool *uncertain = nullptr, bool remove = false)
{
	std::string body;
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	auto handle = curl.get();
	require(handle && !curl_easy_setopt(handle, CURLOPT_URL, url.c_str()) &&
			!curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) &&
			!curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 5L) &&
			!curl_easy_setopt(handle, CURLOPT_TIMEOUT, 30L) &&
			!curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive) &&
			!curl_easy_setopt(handle, CURLOPT_WRITEDATA, &body), "cannot configure lakeFS request");
	if (*api.token)
		require(!*api.access && !*api.secret && std::string_view(api.token).find_first_of("\r\n") == std::string::npos &&
				!curl_easy_setopt(handle, CURLOPT_HTTPAUTH, long(CURLAUTH_BEARER)) &&
				!curl_easy_setopt(handle, CURLOPT_XOAUTH2_BEARER, api.token), "invalid lakeFS bearer configuration");
	else
		require(*api.access && *api.secret && !curl_easy_setopt(handle, CURLOPT_HTTPAUTH, long(CURLAUTH_BASIC)) &&
				!curl_easy_setopt(handle, CURLOPT_USERNAME, api.access) &&
				!curl_easy_setopt(handle, CURLOPT_PASSWORD, api.secret), "configure lakeFS API credentials");
	std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
	if (remove)
		require(!curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "DELETE"), "cannot configure lakeFS cleanup");
	if (!post.empty())
	{
		headers.reset(curl_slist_append(nullptr, "Content-Type: application/json"));
		require(headers && !curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get()) &&
				!curl_easy_setopt(handle, CURLOPT_POSTFIELDS, post.c_str()), "cannot configure lakeFS mutation");
		// A lost response to a mutation may mean the server committed it.
		*uncertain = true;
	}
	auto rc = curl_easy_perform(handle);
	if (rc != CURLE_OK)
		throw std::runtime_error(std::string("lakeFS request failed: ") + curl_easy_strerror(rc));
	long status = 0;
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
	if (uncertain && status >= 400 && status < 500 && status != 408)
		*uncertain = false;
	if (status != 200 && !(remove && status == 204) && (post.empty() || (status != 201 && status != 204)))
		throw std::runtime_error("lakeFS API returned HTTP " + std::to_string(status));
	return body;
}

Json
response(const std::string &body)
{
	try
	{
		return Json::parse(body, [](int depth, Json::parse_event_t, Json &) {
			require(depth < 64, "lakeFS response too deep");
			return true;
		});
	}
	catch (...)
	{
		throw std::runtime_error("invalid lakeFS response");
	}
}

std::string
commit_id(const std::string &id)
{
	require(id.size() == 64 && id.find_first_not_of("0123456789abcdef") == std::string::npos,
			"invalid lakeFS commit ID");
	return id;
}
} // namespace

std::string
vpq::lakefs_resolve(const vpq_lakefs &api, const std::string &repo, const std::string &ref)
{
	check_repo(repo);
	if (ref.starts_with("commit:"))
		return commit_id(ref.substr(7));
	bool tag = ref.starts_with("tag:");
	require(tag || ref.starts_with("branch:"), "expected lakefs_ref of the form branch:name, tag:name or commit:id");
	auto name = ref.substr(tag ? 4 : 7);
	auto url = repository_url(api, repo) + (tag ? "tags/" : "branches/") + segment(name);
	auto result = response(request(api, url));
	require(result.contains("id") && result.at("id") == name && result.contains("commit_id") &&
			result.at("commit_id").is_string(), "invalid lakeFS reference response");
	return commit_id(result.at("commit_id").get<std::string>());
}

std::string
vpq::lakefs_run(const vpq_lakefs &api, vpq_lakefs_op op, const std::string &repo,
				const std::string &first, const std::string &second, const char *after,
				int parent, bool *uncertain)
{
	check_repo(repo);
	auto url = repository_url(api, repo);
	auto name = segment(first);
	Json body;
	std::string field;
	switch (op)
	{
		case VPQ_LAKEFS_DROP_STAGE:
			require(first.starts_with("vpq-"), "invalid lakeFS staging branch");
			return request(api, url + "branches/" + name, {}, nullptr, true);
		case VPQ_LAKEFS_BRANCH:
			url += "branches";
			body = {{"name", first}, {"source", second}};
			break;
		case VPQ_LAKEFS_TAG:
			url += "tags";
			body = {{"id", first}, {"ref", second}};
			field = "commit_id";
			break;
		case VPQ_LAKEFS_COMMIT:
			url += "branches/" + name + "/commits";
			body = {{"message", second}};
			field = "id";
			break;
		case VPQ_LAKEFS_MERGE:
			url += "refs/" + name + "/merge/" + segment(second);
			body = Json::object();
			field = "reference";
			break;
		case VPQ_LAKEFS_REVERT:
			require(parent > 0, "lakeFS parent number must be positive");
			url += "branches/" + name + "/revert";
			body = {{"ref", second}, {"parent_number", parent}};
			break;
		case VPQ_LAKEFS_DIFF:
		{
			url += "refs/" + name + "/diff/" + segment(second) + "?type=two_dot";
			if (*after)
			{
				std::unique_ptr<char, decltype(&curl_free)> cursor(curl_easy_escape(nullptr, after, 0), curl_free);
				require(cursor != nullptr, "cannot encode lakeFS diff cursor");
				url += std::string("&after=") + cursor.get();
			}
			auto page = request(api, url);
			auto result = response(page);
			require(result.contains("results") && result.at("results").is_array() &&
					result.contains("pagination") && result.at("pagination").is_object(), "invalid lakeFS diff");
			return page;
		}
		default:
			throw std::runtime_error("invalid lakeFS operation");
	}
	auto reply = request(api, url, body.dump(), uncertain);
	if (op == VPQ_LAKEFS_REVERT)
		return {};
	if (op == VPQ_LAKEFS_BRANCH)
		return commit_id(reply); // CreateBranch returns plain text.
	auto result = response(reply);
	require(result.contains(field) && result.at(field).is_string(), "missing lakeFS commit ID");
	return commit_id(result.at(field).get<std::string>());
}
