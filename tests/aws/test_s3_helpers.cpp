// Offline checks for the shared sci::aws library: SDK reference counting and
// client construction. Nothing here touches the network.
#include "sci/aws/S3.h"
#include "sci/aws/Sdk.h"

#include <cassert>
#include <iostream>

int main() {
    assert(!sci::aws::SdkGuard::active());
    {
        sci::aws::SdkGuard outer;
        assert(sci::aws::SdkGuard::active());
        {
            sci::aws::SdkGuard inner;  // second reference: no re-init
            assert(sci::aws::SdkGuard::active());
        }
        assert(sci::aws::SdkGuard::active());  // still held by outer

        sci::aws::ClientOptions options;
        options.max_connections = 7;
        options.request_timeout_ms = 1234;
        const auto config = sci::aws::make_client_config(options);
        assert(config.maxConnections == 7);
        assert(config.requestTimeoutMs == 1234);
        assert(config.region == sci::aws::kRegion);

        auto client = sci::aws::make_public_s3_client(options);
        assert(client != nullptr);
    }
    assert(!sci::aws::SdkGuard::active());

    assert(sci::aws::s3_uri("bucket", "a/b.gz") == "s3://bucket/a/b.gz");

    // Download size checks: a truncated body must not pass for the object.
    using sci::aws::check_body_size;
    std::string err;
    assert(check_body_size(1000, 1000, std::nullopt, &err));
    assert(!check_body_size(600, 1000, std::nullopt, &err));
    assert(err.find("Content-Length") != std::string::npos);
    assert(!check_body_size(1200, 1000, std::nullopt, &err));
    assert(check_body_size(0, 0, std::nullopt, &err));      // empty object
    assert(check_body_size(500, 0, std::nullopt, &err));    // header missing: unknown
    assert(check_body_size(500, -1, std::nullopt, &err));
    const auto range = std::make_optional(std::make_pair<std::uint64_t, std::uint64_t>(100, 199));
    assert(check_body_size(100, 5000, range, &err));        // range wins over Content-Length
    assert(!check_body_size(99, 99, range, &err));
    assert(err.find("short byte range") != std::string::npos);
    std::cout << "sci::aws helpers OK" << std::endl;
    return 0;
}
