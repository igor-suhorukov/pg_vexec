// SPDX-License-Identifier: Apache-2.0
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
request(const vpq_lakefs &api, const std::string &url)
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
	auto rc = curl_easy_perform(handle);
	if (rc != CURLE_OK)
		throw std::runtime_error(std::string("lakeFS request failed: ") + curl_easy_strerror(rc));
	long status = 0;
	curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
	if (status != 200)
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
