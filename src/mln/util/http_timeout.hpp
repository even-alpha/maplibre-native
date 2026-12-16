#pragma once

#include <mln/storage/response.hpp>
#include <mln/util/chrono.hpp>

#include <optional>

namespace mln {
namespace http {

Duration errorRetryTimeout(Response::Error::Reason failedRequestReason,
                           uint32_t failedRequests,
                           std::optional<Timestamp> retryAfter = std::nullopt);

/// The longest a tile request waits to retry after a server or connection error.
constexpr Duration maxTileErrorRetryTimeout = std::chrono::seconds(30);

/// errorRetryTimeout for a tile request: the same back-off, capped at maxTileErrorRetryTimeout
/// after a server or connection error, so a tile in view loads soon after its server recovers.
Duration tileErrorRetryTimeout(Response::Error::Reason failedRequestReason,
                               uint32_t failedRequests,
                               std::optional<Timestamp> retryAfter = std::nullopt);

Duration expirationTimeout(std::optional<Timestamp> expires, uint32_t expiredRequests);

} // namespace http
} // namespace mln
