#include "sci/aws/S3.h"

#include <aws/core/auth/AWSCredentialsProvider.h>
#include <aws/s3/model/GetObjectRequest.h>
#include <aws/s3/model/ListObjectsV2Request.h>

namespace sci::aws {

Aws::Client::ClientConfiguration make_client_config(const ClientOptions& options) {
    Aws::Client::ClientConfiguration config;
    config.region = options.region;
    config.connectTimeoutMs = options.connect_timeout_ms;
    config.requestTimeoutMs = options.request_timeout_ms;
    config.maxConnections = options.max_connections;
    config.enableTcpKeepAlive = options.tcp_keep_alive;
    return config;
}

std::shared_ptr<Aws::S3::S3Client> make_public_s3_client(const ClientOptions& options) {
    // The NOAA buckets are public: anonymous access skips the credential
    // provider chain (and its IMDS timeouts off EC2).
    return std::make_shared<Aws::S3::S3Client>(
        std::make_shared<Aws::Auth::AnonymousAWSCredentialsProvider>(),
        make_client_config(options),
        Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never,
        /*useVirtualAddressing=*/true);
}

ListResult list_objects(Aws::S3::S3Client& client, const std::string& bucket,
                        const std::string& prefix, const ListOptions& options) {
    ListResult result;
    Aws::String continuation;
    for (int page = 0; page < options.max_pages; ++page) {
        Aws::S3::Model::ListObjectsV2Request req;
        req.WithBucket(bucket).WithPrefix(prefix);
        if (!options.delimiter.empty()) req.SetDelimiter(options.delimiter);
        if (!continuation.empty()) {
            req.SetContinuationToken(continuation);
        } else if (!options.start_after.empty()) {
            req.SetStartAfter(options.start_after);
        }

        ++result.pages;
        auto outcome = client.ListObjectsV2(req);
        if (!outcome.IsSuccess()) {
            result.error = outcome.GetError().GetMessage();
            return result;
        }
        const auto& page_result = outcome.GetResult();
        for (const auto& obj : page_result.GetContents()) {
            ObjectInfo info;
            info.key = obj.GetKey();
            info.size = obj.GetSize();
            info.last_modified = std::chrono::system_clock::time_point(
                std::chrono::milliseconds(obj.GetLastModified().Millis()));
            result.objects.push_back(std::move(info));
        }
        for (const auto& common : page_result.GetCommonPrefixes()) {
            result.common_prefixes.push_back(common.GetPrefix());
        }
        if (!page_result.GetIsTruncated()) break;
        continuation = page_result.GetNextContinuationToken();
        if (continuation.empty()) break;
    }
    result.ok = true;
    return result;
}

bool check_body_size(std::uint64_t got, std::int64_t content_length,
                     const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range,
                     std::string* error) {
    if (range) {
        const std::uint64_t expected = range->second - range->first + 1;
        if (got != expected) {
            if (error) {
                *error = "short byte range: " + std::to_string(got) + "/" +
                         std::to_string(expected) + " bytes";
            }
            return false;
        }
        return true;
    }
    if (content_length > 0 && got != static_cast<std::uint64_t>(content_length)) {
        if (error) {
            *error = "body length " + std::to_string(got) + " does not match Content-Length " +
                     std::to_string(content_length);
        }
        return false;
    }
    return true;
}

namespace {

template <typename Buffer>
bool get_object_into(Aws::S3::S3Client& client, const std::string& bucket,
                     const std::string& key, Buffer& out, std::string* error,
                     const GetOptions& options) {
    out.clear();
    Aws::S3::Model::GetObjectRequest req;
    req.WithBucket(bucket).WithKey(key);
    if (options.range) {
        req.SetRange("bytes=" + std::to_string(options.range->first) + "-" +
                     std::to_string(options.range->second));
    }

    auto outcome = client.GetObject(req);
    if (!outcome.IsSuccess()) {
        if (error) *error = outcome.GetError().GetMessage();
        return false;
    }

    auto result = outcome.GetResultWithOwnership();
    auto& body = result.GetBody();
    const auto content_length = result.GetContentLength();
    if (content_length > 0) out.reserve(static_cast<size_t>(content_length));

    char chunk[64 * 1024];
    while (true) {
        if (options.should_stop && options.should_stop()) {
            if (error) *error = "download abandoned";
            return false;
        }
        body.read(chunk, sizeof(chunk));
        const std::streamsize got = body.gcount();
        if (got > 0) {
            out.insert(out.end(), chunk, chunk + got);
        }
        if (!body) break;
    }

    // The loop above ends on EOF and on a read error alike; a connection cut
    // mid-body must not pass for a complete object.
    if (body.bad()) {
        if (error) *error = "read error after " + std::to_string(out.size()) + " bytes";
        return false;
    }
    return check_body_size(out.size(), content_length, options.range, error);
}

} // namespace

bool get_object(Aws::S3::S3Client& client, const std::string& bucket,
                const std::string& key, std::vector<std::uint8_t>& out,
                std::string* error, const GetOptions& options) {
    return get_object_into(client, bucket, key, out, error, options);
}

bool get_object(Aws::S3::S3Client& client, const std::string& bucket,
                const std::string& key, std::string& out,
                std::string* error, const GetOptions& options) {
    return get_object_into(client, bucket, key, out, error, options);
}

std::string s3_uri(const std::string& bucket, const std::string& key) {
    return "s3://" + bucket + "/" + key;
}

} // namespace sci::aws
