#include "hosts/Bunny.h"
#include "core/Log.h"
#include "core/Util.h"
#include "media/Cipher.h"
#include <mbedtls/sha256.h>
#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <optional>

namespace cg
{
	namespace
	{
		HostError failure(const HttpResponse &r)
		{
			if (r.networkFailed())
			{
				return HostError(kBunnyHostId, HostError::Kind::Network, r.error);
			}
			const Json j = Json::parse(r.body, nullptr, false);
			const std::string message = j.is_object() && j.contains("Message") && j["Message"].is_string() ? j["Message"].get<std::string>() : std::string();
			const std::string detail = "HTTP " + std::to_string(r.status) + (message.empty() ? "" : ": " + message);
			if (r.status == 401 || r.status == 403)
			{
				return HostError(kBunnyHostId, HostError::Kind::Rejected, "the storage name, hostname or password is not right, or the account is suspended (" + detail + ")");
			}
			// Bunny answers 400 also when too many requests run at once
			return HostError(kBunnyHostId, r.status == 404 ? HostError::Kind::Http : HostError::Kind::Transient, detail);
		}
	}

	void BunnyProvider::setKey(const std::string &zone, const std::string &host, const std::string &password)
	{
		std::lock_guard l(m_mutex);
		m_zone = zone;
		m_host = host;
		m_password = password;
	}

	bool BunnyProvider::configured() const
	{
		std::lock_guard l(m_mutex);
		return !m_zone.empty() && !m_host.empty() && !m_password.empty();
	}

	BunnyProvider::Zone BunnyProvider::zone() const
	{
		std::lock_guard l(m_mutex);
		if (m_zone.empty() || m_password.empty())
		{
			throw HostError(id(), HostError::Kind::Rejected, "the access data is not set, fill it in under Settings → Hosts");
		}
		// the password must never be sent anywhere else
		if (m_baseUrl.empty() && (!endsWith(m_host, ".bunnycdn.com") || m_host.find_first_of("/@:?# ") != std::string::npos))
		{
			throw HostError(id(), HostError::Kind::Rejected, "the hostname must be like " + kDefaultHost);
		}
		return {(m_baseUrl.empty() ? "https://" + m_host : m_baseUrl) + "/" + HttpSession::escape(m_zone) + "/", m_zone, m_password};
	}

	double BunnyProvider::monthlyPrice(int64_t bytes) const
	{
		return std::max(1.0, double(bytes) / 1e9 * 0.01);
	}

	std::string BunnyProvider::check()
	{
		const std::string name = zone().name;
		const Bytes data{'c', 'h', 'e', 'c', 'k'};
		StoreRequest q;
		q.size = int64_t(data.size());
		q.sha256 = sha256Hex(data);
		const UploadedImage up = store(q, [&](int64_t at, int64_t n) { return Bytes(data.begin() + at, data.begin() + at + n); }, {});
		const StoredCopy copy = copyOf(id(), up.imageUrl, up.extra);
		Bytes part;
		std::string readError, removeError;
		const bool readable = read(copy, 1, 2, part, &readError) && part == Bytes{'h', 'e'};
		const bool removed = remove(copy, &removeError);
		if (!readable)
		{
			throw HostError(id(), HostError::Kind::Rejected, "uploading works, reading a part of a file does not, videos could not be played: " + readError);
		}
		if (!removed)
		{
			throw HostError(id(), HostError::Kind::Rejected, "uploading works, deleting does not: " + removeError);
		}
		return name;
	}

	void BunnyProvider::ping()
	{
		const Zone z = zone();
		int64_t size = -1;
		bool ranges = false;
		const HttpResponse r = m_http.probe(z.url + "cloud-gallery/status-check", &size, &ranges, access(z));
		if (!r.ok() && r.status != 404)
		{
			throw failure(r);
		}
	}

	UploadedImage BunnyProvider::store(const StoreRequest &q, const Reader &reader, const ProgressFn &progress)
	{
		const std::string key = newKey(q);
		const Zone z = zone();
		const std::string path = "cloud-gallery/" + newUuid() + (q.encrypt || q.suffix.empty() ? "" : "." + q.suffix);
		const int64_t total = q.encrypt ? sealedSize(q.size) : q.size;

		mbedtls_sha256_context sha;
		mbedtls_sha256_init(&sha);
		mbedtls_sha256_starts(&sha, 0);
		std::exception_ptr problem;
		Bytes chunk;
		size_t used = 0;
		int64_t at = 0;
		auto next = [&]
		{
			const int64_t n = std::min(kReadStep, q.size - at);
			chunk = reader(at, n);
			used = 0;
			if (int64_t(chunk.size()) != n)
			{
				throw HostError(id(), HostError::Kind::LocalFile, "cannot read the file");
			}
			mbedtls_sha256_update(&sha, chunk.data(), chunk.size());
			if (at + n == q.size)
			{
				// checked before the last bytes leave, so a changed file is never completed
				Bytes digest(32);
				mbedtls_sha256_finish(&sha, digest.data());
				std::string hex;
				for (const uint8_t b : digest)
				{
					hex += "0123456789abcdef"[b >> 4];
					hex += "0123456789abcdef"[b & 15];
				}
				if (hex != q.sha256)
				{
					throw HostError(id(), HostError::Kind::LocalFile, "the file changed before the upload (SHA-256 mismatch)");
				}
			}
			if (q.encrypt)
			{
				Bytes sealed;
				if (!sealBlocks(chunk, key, at / kSealBlock, q.size, sealed))
				{
					throw HostError(id(), HostError::Kind::LocalFile, "cannot encrypt the file, it was not uploaded");
				}
				chunk = std::move(sealed);
			}
			at += n;
		};
		const HttpSession::BodySource source = [&](char *to, size_t size) -> std::optional<size_t>
		{
			try
			{
				if (used == chunk.size() && at < q.size)
				{
					next();
				}
			}
			catch (...)
			{
				problem = std::current_exception();
				return std::nullopt;
			}
			const size_t n = std::min(size, chunk.size() - used);
			std::memcpy(to, chunk.data() + used, n);
			used += n;
			return n;
		};
		Headers headers = access(z);
		headers.emplace_back("Content-Type", "application/octet-stream");
		const HttpResponse r = m_http.putStream(z.url + path, total, source, headers, progress);
		mbedtls_sha256_free(&sha);
		if (problem)
		{
			std::rethrow_exception(problem);
		}
		if (!r.ok())
		{
			throw failure(r);
		}
		UploadedImage up = stored(path, path, q, key);
		const StoredCopy copy = copyOf(id(), up.imageUrl, up.extra);
		if (probe(copy) == Presence::Gone)
		{
			throw HostError(id(), HostError::Kind::Transient, "the uploaded file is not there");
		}
		return up;
	}

	Bytes BunnyProvider::fetch(const StoredCopy &copy, int64_t from, int64_t to, int64_t total, const std::function<bool()> &cancelled)
	{
		const Zone z = zone();
		const HttpResponse r = m_http.getRange(z.url + copy.fileId, from, to, cancelled, access(z));
		if (!r.ok())
		{
			throw failure(r);
		}
		if (r.status != 206 && !(from == 0 && to == total - 1))
		{
			throw HostError(id(), HostError::Kind::Unsupported, "the storage does not send parts of a file");
		}
		return Bytes(r.body.begin(), r.body.end());
	}

	bool BunnyProvider::download(const StoredCopy &copy, const std::string &path, std::string *error, const std::function<bool()> &cancelled, const ProgressFn &progress)
	{
		auto fail = [&](const std::string &message)
		{
			if (error)
			{
				*error = message;
			}
			return false;
		};
		if (!copy.valid())
		{
			return fail("invalid copy");
		}
		const std::string stored = copy.key.empty() ? path : path + ".sealed";
		try
		{
			const Zone z = zone();
			const int64_t total = copy.key.empty() ? copy.size : sealedSize(copy.size);
			const HttpResponse r = m_http.getToFile(z.url + copy.fileId, stored, access(z), 0, cancelled, [&](int64_t got, int64_t)
			{
				if (progress)
				{
					progress(std::min(got, copy.size), copy.size);
				}
			});
			if (!r.ok() || fileSize(stored) != total)
			{
				removeFile(stored);
				return fail(r.ok() ? "Bunny sent a different number of bytes" : failure(r).message());
			}
		}
		catch (const HostError &e)
		{
			return fail(e.message());
		}
		if (copy.key.empty())
		{
			return true;
		}
		std::ifstream in(u8path(stored), std::ios::binary);
		std::ofstream out(u8path(path), std::ios::binary | std::ios::trunc);
		bool ok = bool(in) && bool(out);
		for (int64_t at = 0; at < copy.size && ok; at += kReadStep)
		{
			Bytes sealed(size_t(sealedSize(std::min(kReadStep, copy.size - at)))), plain;
			in.read(reinterpret_cast<char *>(sealed.data()), std::streamsize(sealed.size()));
			ok = bool(in) && openBlocks(sealed, copy.key, at / kSealBlock, copy.size, plain);
			if (ok)
			{
				out.write(reinterpret_cast<const char *>(plain.data()), std::streamsize(plain.size()));
				ok = bool(out);
			}
		}
		in.close();
		out.close();
		removeFile(stored);
		return ok && out ? true : fail("the copy on Bunny cannot be decrypted or written");
	}

	StorageProvider::Presence BunnyProvider::probe(const StoredCopy &copy)
	{
		try
		{
			const Zone z = zone();
			int64_t size = -1;
			bool ranges = false;
			const HttpResponse r = m_http.probe(z.url + copy.fileId, &size, &ranges, access(z));
			if (r.status == 404)
			{
				return Presence::Gone;
			}
			if (r.ok() && size == (copy.key.empty() ? copy.size : sealedSize(copy.size)))
			{
				return Presence::Present;
			}
			log::warn("bunny", "cannot check " + copy.fileId + ": " + (r.ok() ? "unexpected size " + std::to_string(size) : failure(r).message()));
		}
		catch (const HostError &e)
		{
			log::warn("bunny", "cannot check " + copy.fileId + ": " + e.message());
		}
		return Presence::Unknown;
	}

	bool BunnyProvider::remove(const StoredCopy &copy, std::string *error)
	{
		auto fail = [&](const std::string &message)
		{
			if (error)
			{
				*error = message;
			}
			return false;
		};
		// an empty or folder path would delete everything inside
		if (!startsWith(copy.fileId, "cloud-gallery/") || copy.fileId.size() < 40 || endsWith(copy.fileId, "/") || copy.fileId.find("..") != std::string::npos)
		{
			return fail("invalid file name");
		}
		try
		{
			const Zone z = zone();
			const HttpResponse r = m_http.del(z.url + copy.fileId, access(z));
			return r.ok() || r.status == 404 ? true : fail(failure(r).message());
		}
		catch (const HostError &e)
		{
			return fail(e.message());
		}
	}
}
