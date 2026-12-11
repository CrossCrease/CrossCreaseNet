// SPDX-FileCopyrightText: 2026 CrossCrease
// SPDX-License-Identifier: GPL-2.0-or-later

#include "id_account.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <system_error>
#include <vector>
#include <cstdio>

#if !defined(_WIN32)
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace CrossCrease::FriendsPanel::IdAccount {
namespace {

constexpr const char* DEFAULT_URL     = "https://net.crosscrease.com/v1";
constexpr const char* PLAYER_SIGNATURE = "crosscrease-id-v1";

// --- SHA-256 (FIPS 180-4) and HMAC (RFC 2104) ------------------------------------------------------

constexpr std::array<uint32_t, 64> K = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

uint32_t Rotr(uint32_t x, int n) {
	return (x >> n) | (x << (32 - n));
}

std::string Sha256(const std::string& data) {
	std::array<uint32_t, 8> h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	                             0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	std::string message = data;
	const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
	message += static_cast<char>(0x80);
	while (message.size() % 64 != 56) message += '\0';
	for (int i = 7; i >= 0; i--) message += static_cast<char>((bits >> (i * 8)) & 0xff);
	for (size_t block = 0; block < message.size(); block += 64) {
		std::array<uint32_t, 64> w {};
		for (int i = 0; i < 16; i++) {
			const auto* p = reinterpret_cast<const unsigned char*>(message.data() + block + i * 4);
			w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
		}
		for (int i = 16; i < 64; i++) {
			const uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
			const uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; i++) {
			const uint32_t t1 = hh + (Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
			const uint32_t t2 = (Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
			hh = g;
			g  = f;
			f  = e;
			e  = d + t1;
			d  = c;
			c  = b;
			b  = a;
			a  = t1 + t2;
		}
		h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
	}
	std::string digest;
	for (uint32_t v: h) {
		for (int i = 3; i >= 0; i--) digest += static_cast<char>((v >> (i * 8)) & 0xff);
	}
	return digest;
}

std::string Hex(const std::string& bytes) {
	constexpr char digits[] = "0123456789abcdef";
	std::string    out;
	for (unsigned char c: bytes) {
		out += digits[c >> 4];
		out += digits[c & 15];
	}
	return out;
}

std::string Env(const char* name) {
	const char* value = std::getenv(name);
	return value != nullptr ? std::string(value) : std::string();
}

} // namespace

std::string Sha256Hex(const std::string& text) {
	return Hex(Sha256(text));
}

std::string RandomHex(size_t bytes) {
	std::string buffer(bytes, '\0');
#if defined(_WIN32)
	if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(bytes),
	                    BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		return {};
	}
#else
	std::ifstream random("/dev/urandom", std::ios::binary);
	if (!random.read(buffer.data(), static_cast<std::streamsize>(bytes))) return {};
#endif
	return Hex(buffer);
}

bool OpenInBrowser(const std::string& url) {
	if (url.rfind("https://", 0) != 0 && url.rfind("http://127.0.0.1", 0) != 0) return false;
#if defined(_WIN32)
	const int    size = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
	std::wstring wide(size > 0 ? size : 1, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wide.data(), size);
	return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
#else
	pid_t       pid  = 0;
	std::string copy = url;
	char*       argv[] = {const_cast<char*>("xdg-open"), copy.data(), nullptr};
	if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) != 0) return false;
	int status = 0;
	waitpid(pid, &status, 0);
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

std::string HmacSha256Hex(const std::string& key, const std::string& text) {
	std::string block = key.size() > 64 ? Sha256(key) : key;
	block.resize(64, '\0');
	std::string inner(64, '\0'), outer(64, '\0');
	for (size_t i = 0; i < 64; i++) {
		inner[i] = static_cast<char>(block[i] ^ 0x36);
		outer[i] = static_cast<char>(block[i] ^ 0x5c);
	}
	return Hex(Sha256(outer + Sha256(inner + text)));
}

std::filesystem::path FilePath() {
	if (const std::string over = Env("CROSSCREASE_ID_FILE"); !over.empty()) return std::filesystem::path(over);
#if defined(_WIN32)
	const std::string base = Env("APPDATA");
	if (!base.empty()) return std::filesystem::path(base) / "CrossCrease" / "crosscrease-id.json";
#else
	if (const std::string xdg = Env("XDG_CONFIG_HOME"); !xdg.empty())
		return std::filesystem::path(xdg) / "CrossCrease" / "crosscrease-id.json";
	if (const std::string home = Env("HOME"); !home.empty())
		return std::filesystem::path(home) / ".config" / "CrossCrease" / "crosscrease-id.json";
#endif
	return {};
}

std::optional<Account> Load() {
	const auto path = FilePath();
	if (path.empty()) return std::nullopt;
	std::ifstream in(path, std::ios::binary);
	if (!in) return std::nullopt;
	try {
		const auto doc = nlohmann::json::parse(in);
		Account    account {doc.at("id").get<std::string>(), doc.at("name").get<std::string>(),
                          doc.at("secret").get<std::string>()};
		static const std::regex id("[0-9a-f]{32}"), secret("[0-9a-f]{64}");
		if (!std::regex_match(account.id, id) || !std::regex_match(account.secret, secret) || account.name.empty())
			return std::nullopt;
		return account;
	} catch (...) {
		return std::nullopt;
	}
}

bool Save(const Account& account) {
	const auto path = FilePath();
	if (path.empty()) return false;
	std::error_code error;
	std::filesystem::create_directories(path.parent_path(), error);
	// A name of its own: the launcher and other games may write the same file at the same time.
	char unique[32];
	std::snprintf(unique, sizeof(unique), ".%llx.tmp",
	              static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
	const auto temporary = path.parent_path() / (path.filename().string() + unique);
	{
#if !defined(_WIN32)
		// Readable by this user only (the secret signs in as the player).
		const int descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (descriptor < 0) return false;
		::close(descriptor);
#endif
		std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
		if (!out) return false;
		out << nlohmann::json {{"schema", 1}, {"id", account.id}, {"name", account.name}, {"secret", account.secret}}
		           .dump(2)
		    << "\n";
		if (!out) return false;
	}
	std::filesystem::rename(temporary, path, error);
	if (error) std::filesystem::remove(temporary, error);
	return !error;
}

void Remove() {
	std::error_code error;
	if (const auto path = FilePath(); !path.empty()) std::filesystem::remove(path, error);
}

// CROSSCREASE_ID_URL is for a local test service only: http://127.0.0.1, http://localhost or
// http://[::1], with an optional port and path. Anything else (another host, https elsewhere) is
// ignored, so a changed environment cannot send names and passwords to someone else.
std::string ServiceUrl() {
	static const std::regex local(R"(http://(127\.0\.0\.1|localhost|\[::1\])(:[0-9]{1,5})?(/[A-Za-z0-9/_.-]*)?)");
	const std::string over = Env("CROSSCREASE_ID_URL");
	if (!over.empty() && std::regex_match(over, local)) return over;
	return DEFAULT_URL;
}

std::pair<int, std::string> HttpsPost(const std::string& url, const std::string& body) {
#if defined(_WIN32)
	const std::wstring wide(url.begin(), url.end()); // the address is ASCII
	URL_COMPONENTS     parts {};
	parts.dwStructSize      = sizeof(parts);
	wchar_t host[256] {}, path[1024] {};
	parts.lpszHostName      = host;
	parts.dwHostNameLength  = 256;
	parts.lpszUrlPath       = path;
	parts.dwUrlPathLength   = 1024;
	if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) return {0, {}};
	const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
	HINTERNET  session = WinHttpOpen(L"CrossCreaseNet", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
	                                 WINHTTP_NO_PROXY_BYPASS, 0);
	if (session == nullptr) return {0, {}};
	WinHttpSetTimeouts(session, 5000, 5000, 10000, 15000);
	std::pair<int, std::string> result {0, {}};
	HINTERNET connection = WinHttpConnect(session, host, parts.nPort, 0);
	HINTERNET request    = connection == nullptr ? nullptr
	                                             : WinHttpOpenRequest(connection, L"POST", path, nullptr, WINHTTP_NO_REFERER,
	                                                                  WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
	if (request != nullptr &&
	    WinHttpSendRequest(request, L"Content-Type: application/json\r\n", static_cast<DWORD>(-1),
	                       const_cast<char*>(body.data()), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
	    WinHttpReceiveResponse(request, nullptr)) {
		DWORD status = 0, size = sizeof(status);
		WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
		                    &status, &size, WINHTTP_NO_HEADER_INDEX);
		std::string text;
		for (;;) {
			DWORD available = 0;
			if (!WinHttpQueryDataAvailable(request, &available) || available == 0 || text.size() > (1u << 20)) break;
			std::vector<char> chunk(available);
			DWORD             read = 0;
			if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) break;
			text.append(chunk.data(), read);
		}
		result = {static_cast<int>(status), std::move(text)};
	}
	if (request != nullptr) WinHttpCloseHandle(request);
	if (connection != nullptr) WinHttpCloseHandle(connection);
	WinHttpCloseHandle(session);
	return result;
#else
	(void)url;
	(void)body;
	return {0, {}};
#endif
}

std::string SignedRequest(const Account& account, const nlohmann::json& data) {
	const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
	                       std::chrono::system_clock::now().time_since_epoch()).count();
	// A fresh request id: the ID service refuses a signature it has already seen (replay guard).
	nlohmann::json signed_data = data;
	signed_data["rid"] = RandomHex(16);
	const std::string payload = signed_data.dump();
	return nlohmann::json {{"id", account.id},
	                       {"time", stamp},
	                       {"payload", payload},
	                       {"signature", HmacSha256Hex(account.secret, std::string(PLAYER_SIGNATURE) + "\n" +
	                                                                     std::to_string(stamp) + "\n" + payload)}}
	    .dump();
}

} // namespace CrossCrease::FriendsPanel::IdAccount
