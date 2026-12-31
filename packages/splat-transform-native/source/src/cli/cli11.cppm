module;
#include <CLI/CLI.hpp>

export module splat_transform.cli11;

export namespace CLI { // NOLINT(readability-identifier-naming)
using CLI::App;
using CLI::Option;
using CLI::ParseError;
using CLI::RequiredError;

namespace FailureMessage { // NOLINT(readability-identifier-naming)
using CLI::FailureMessage::help;
using CLI::FailureMessage::simple;
} // namespace FailureMessage
} // namespace CLI
