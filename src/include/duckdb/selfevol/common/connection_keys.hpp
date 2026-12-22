#pragma once

namespace duckdb {
namespace selfevol {
namespace connection_keys {
constexpr const char *FILTER_OBSERVATION = "selfevol.native_filter_observation.v1";
constexpr const char *PROJECTION_OBSERVATION = "selfevol.projection_observation.v1";
constexpr const char *FILTER_BINDING = "selfevol.experimental_filter.v1";
constexpr const char *PROJECTION_BINDING = "selfevol.experimental_projection.v1";
} // namespace connection_keys
} // namespace selfevol
} // namespace duckdb
