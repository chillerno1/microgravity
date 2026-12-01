// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "conversation.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "json.h"

namespace microgravity {

namespace {

constexpr std::size_t maximum_record_bytes = std::size_t{16} * 1024 * 1024;

std::string systemError(const std::string_view operation) {
    const int error_number = errno;
    return std::string(operation) + ": " + std::generic_category().message(error_number);
}

std::string_view environmentValue(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string_view(value) : std::string_view{};
}

std::expected<std::uint64_t, std::string> unsignedMember(const std::string_view object, const std::string_view name) {
    auto member = json::scalarMember(object, name);
    if (!member) {
        return std::unexpected(member.error());
    }
    std::uint64_t value = 0;
    const char* begin = std::to_address(member->begin());
    const char* end = std::to_address(member->end());
    const auto [parsed_end, error] = std::from_chars(begin, end, value);
    if (error != std::errc{} || parsed_end != end) {
        return std::unexpected("JSON member '" + std::string(name) + "' is not an unsigned integer");
    }
    return value;
}

std::expected<std::vector<std::string>, std::string> itemArray(const std::string_view object) {
    auto member = json::scalarMember(object, "items");
    if (!member) {
        return std::unexpected(member.error());
    }
    auto elements = json::jsonArrayElements(*member);
    if (!elements) {
        return std::unexpected(elements.error());
    }
    std::vector<std::string> items;
    items.reserve(elements->size());
    for (const std::string_view element : *elements) {
        items.emplace_back(element);
    }
    return items;
}

std::expected<ConversationMetadata, std::string> parseMetadata(const std::string_view line) {
    auto type = json::requiredJsonString(line, "type");
    auto version = unsignedMember(line, "version");
    auto id = json::requiredJsonString(line, "id");
    auto created_at = json::requiredJsonString(line, "created_at");
    auto working_directory = json::requiredJsonString(line, "working_directory");
    auto model = json::requiredJsonString(line, "model");
    if (!type || !version || !id || !created_at || !working_directory || !model) {
        if (!type) return std::unexpected(type.error());
        if (!version) return std::unexpected(version.error());
        if (!id) return std::unexpected(id.error());
        if (!created_at) return std::unexpected(created_at.error());
        if (!working_directory) return std::unexpected(working_directory.error());
        return std::unexpected(model.error());
    }
    if (*type != "conversation") {
        return std::unexpected("Conversation file does not begin with metadata");
    }
    if (*version != 1) {
        return std::unexpected("Unsupported conversation file version " + std::to_string(*version));
    }
    return ConversationMetadata{
        .version = static_cast<std::uint32_t>(*version),
        .id = std::move(*id),
        .created_at = std::move(*created_at),
        .working_directory = std::move(*working_directory),
        .model = std::move(*model),
    };
}

std::expected<SavedTurn, std::string> parseTurn(const std::string_view line) {
    auto number = unsignedMember(line, "number");
    auto id = json::requiredJsonString(line, "id");
    auto items = itemArray(line);
    if (!number || !id || !items) {
        if (!number) return std::unexpected(number.error());
        if (!id) return std::unexpected(id.error());
        return std::unexpected(items.error());
    }
    if (items->empty()) {
        return std::unexpected("Saved turn contains no response items");
    }
    return SavedTurn{
        .number = *number,
        .id = std::move(*id),
        .items = std::move(*items),
    };
}

std::expected<std::string, std::string> parseModelRecord(const std::string_view line) {
    auto model = json::requiredJsonString(line, "model");
    if (!model) return std::unexpected(model.error());
    if (model->empty()) return std::unexpected("Model record has an empty model");
    return model;
}

std::string metadataRecord(const ConversationMetadata& metadata) {
    std::string record = R"({"type":"conversation","version":)" + std::to_string(metadata.version) + ",\"id\":";
    json::appendJsonString(record, metadata.id);
    record += ",\"created_at\":";
    json::appendJsonString(record, metadata.created_at);
    record += ",\"working_directory\":";
    json::appendJsonString(record, metadata.working_directory);
    record += ",\"model\":";
    json::appendJsonString(record, metadata.model);
    record += '}';
    return record;
}

std::string turnRecord(const std::uint64_t number, const std::string_view id,
                       const std::span<const std::string> items) {
    std::string record = R"({"type":"turn","number":)" + std::to_string(number) + ",\"id\":";
    json::appendJsonString(record, id);
    record += ",\"items\":[";
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (index != 0) record += ',';
        record += items[index];
    }
    record += "]}";
    return record;
}

std::string modelRecord(const std::string_view model) {
    std::string record = R"({"type":"model","model":)";
    json::appendJsonString(record, model);
    record += '}';
    return record;
}

std::expected<void, std::string> writeAll(const int descriptor, const std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t count = ::write(descriptor, bytes.data() + written, bytes.size() - written);
        if (count < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(systemError("Could not write conversation"));
        }
        written += static_cast<std::size_t>(count);
    }
    return {};
}

struct RecordSpan {
    std::uint64_t offset;
    std::uint64_t length;
};

std::expected<std::string, std::string> readRecord(const std::filesystem::path& path, const RecordSpan span) {
    const std::uint64_t offset = span.offset;
    const std::uint64_t length = span.length;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::unexpected("Could not open conversation '" + path.string() + "'");
    }
    file.seekg(static_cast<std::streamoff>(offset));
    if (!file) {
        return std::unexpected("Could not seek in conversation '" + path.string() + "'");
    }
    std::string line(static_cast<std::size_t>(length), '\0');
    file.read(line.data(), static_cast<std::streamsize>(length));
    if (file.gcount() != static_cast<std::streamsize>(length)) {
        return std::unexpected("Conversation ended while reading a saved turn");
    }
    if (!line.empty() && line.back() == '\n') line.pop_back();
    return line;
}

struct ResumeScan {
    std::optional<ConversationMetadata> metadata;
    std::uint64_t last_turn_number = 0;
};

std::expected<std::uint64_t, std::string> scanTurn(ResumeScan& scan, const std::string_view line) {
    auto turn = parseTurn(line);
    if (!turn) return std::unexpected(turn.error());
    if (turn->number != scan.last_turn_number + 1) {
        return std::unexpected("Conversation turn numbers are not consecutive");
    }
    scan.last_turn_number = turn->number;
    return turn->number;
}

std::expected<std::optional<std::uint64_t>, std::string> scanRecord(ResumeScan& scan, const std::string_view line,
                                                                    const std::uint64_t record_offset) {
    if (line.size() > maximum_record_bytes) {
        return std::unexpected("Conversation record exceeds the size limit");
    }
    auto type = json::requiredJsonString(line, "type");
    if (!type) {
        return std::unexpected("Invalid conversation record at byte " + std::to_string(record_offset) + ": " +
                               type.error());
    }

    if (!scan.metadata) {
        auto parsed = parseMetadata(line);
        if (!parsed) return std::unexpected(parsed.error());
        scan.metadata = std::move(*parsed);
        return std::optional<std::uint64_t>{};
    }
    if (*type == "conversation") {
        return std::unexpected("Conversation contains more than one metadata record");
    }
    if (*type == "turn") {
        auto number = scanTurn(scan, line);
        if (!number) return std::unexpected(number.error());
        return std::optional<std::uint64_t>{*number};
    }
    if (*type == "model") {
        auto model = parseModelRecord(line);
        if (!model) return std::unexpected(model.error());
        scan.metadata->model = std::move(*model);
        return std::optional<std::uint64_t>{};
    }
    return std::unexpected("Unknown conversation record type '" + *type + "'");
}

}  // namespace

std::expected<std::filesystem::path, std::string> homeDirectory() {
    if (const std::string_view custom_home = environmentValue("MICROGRAVITY_HOME"); !custom_home.empty()) {
        return std::filesystem::path(custom_home);
    }
    if (const std::string_view user_home = environmentValue("HOME"); !user_home.empty()) {
        return std::filesystem::path(user_home) / ".microgravity";
    }
    return std::unexpected("Neither MICROGRAVITY_HOME nor HOME is set");
}

std::expected<std::filesystem::path, std::string> conversationDirectory() {
    auto home = homeDirectory();
    if (!home) return std::unexpected(home.error());
    return *home / "conversations";
}

std::expected<ConversationMetadata, std::string> readConversationMetadata(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::string first_line;
    if (!input || !std::getline(input, first_line)) {
        return std::unexpected("Could not read conversation metadata from '" + path.string() + "'");
    }
    return parseMetadata(first_line);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private constructor; every call site is in this file.
ConversationFile::ConversationFile(std::filesystem::path path, const int descriptor, const std::uint64_t file_size)
    : path_(std::move(path)), descriptor_(descriptor), file_size_(file_size) {}

ConversationFile::ConversationFile(ConversationFile&& other) noexcept
    : path_(std::move(other.path_)),
      descriptor_(std::exchange(other.descriptor_, -1)),
      file_size_(other.file_size_),
      turn_locations_(std::move(other.turn_locations_)) {}

ConversationFile& ConversationFile::operator=(ConversationFile&& other) noexcept {
    if (this != &other) {
        if (descriptor_ >= 0) ::close(descriptor_);
        path_ = std::move(other.path_);
        descriptor_ = std::exchange(other.descriptor_, -1);
        file_size_ = other.file_size_;
        turn_locations_ = std::move(other.turn_locations_);
    }
    return *this;
}

ConversationFile::~ConversationFile() {
    if (descriptor_ >= 0) ::close(descriptor_);
}

std::expected<ConversationFile, std::string> ConversationFile::create(const std::filesystem::path& directory,
                                                                      const ConversationMetadata& metadata) {
    if (metadata.id.empty() || metadata.created_at.empty() || metadata.working_directory.empty() ||
        metadata.model.empty()) {
        return std::unexpected("Conversation metadata is incomplete");
    }

    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        return std::unexpected("Could not create conversation directory: " + error.message());
    }
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                                 error);
    if (error) {
        return std::unexpected("Could not protect conversation directory: " + error.message());
    }

    const std::filesystem::path path = directory / (metadata.id + ".jsonl");
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND, 0600);
    if (descriptor < 0) {
        return std::unexpected(systemError("Could not create conversation"));
    }
    ConversationFile file(path, descriptor, 0);
    auto appended = file.appendRecord(metadataRecord(metadata));
    if (!appended) {
        return std::unexpected(appended.error());
    }
    return file;
}

std::expected<ConversationFile, std::string> ConversationFile::open(const std::filesystem::path& path) {
    std::error_code error;
    const std::uint64_t size = std::filesystem::file_size(path, error);
    if (error) {
        return std::unexpected("Could not inspect conversation '" + path.string() + "': " + error.message());
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_APPEND);
    if (descriptor < 0) {
        return std::unexpected(systemError("Could not open conversation for append"));
    }
    return ConversationFile(path, descriptor, size);
}

std::expected<ConversationFile, std::string> ConversationFile::openReadOnly(const std::filesystem::path& path) {
    std::error_code error;
    const std::uint64_t size = std::filesystem::file_size(path, error);
    if (error) {
        return std::unexpected("Could not inspect conversation '" + path.string() + "': " + error.message());
    }
    return ConversationFile(path, -1, size);
}

std::expected<void, std::string> ConversationFile::appendRecord(const std::string_view record) {
    if (descriptor_ < 0) {
        return std::unexpected("Conversation is not open for writing");
    }
    if (record.empty() || record.size() > maximum_record_bytes) {
        return std::unexpected("Conversation record has an invalid size");
    }
    auto written = writeAll(descriptor_, record);
    if (written) written = writeAll(descriptor_, "\n");
    if (!written) {
        [[maybe_unused]] const int truncated = ::ftruncate(descriptor_, static_cast<off_t>(file_size_));
        ::close(std::exchange(descriptor_, -1));
        return written;
    }
    if (::fsync(descriptor_) != 0) {
        const std::string error = systemError("Could not sync conversation");
        [[maybe_unused]] const int truncated = ::ftruncate(descriptor_, static_cast<off_t>(file_size_));
        ::close(std::exchange(descriptor_, -1));
        return std::unexpected(error);
    }
    file_size_ += record.size() + 1;
    return {};
}

std::expected<void, std::string> ConversationFile::appendTurn(const std::uint64_t number, const std::string_view id,
                                                              const std::span<const std::string> items) {
    if (number == 0 || id.empty() || items.empty()) {
        return std::unexpected("Cannot save an incomplete turn");
    }
    const std::uint64_t expected_number = turn_locations_.empty() ? 1 : turn_locations_.back().number + 1;
    if (number != expected_number) {
        return std::unexpected("Conversation turns must be saved in order");
    }
    const std::string record = turnRecord(number, id, items);
    const std::uint64_t offset = file_size_;
    auto appended = appendRecord(record);
    if (!appended) return appended;
    turn_locations_.push_back({
        .number = number,
        .offset = offset,
        .length = record.size() + 1,
    });
    return {};
}

std::expected<void, std::string> ConversationFile::appendModel(const std::string_view model) {
    if (model.empty()) {
        return std::unexpected("Cannot save an empty model");
    }
    return appendRecord(modelRecord(model));
}

std::expected<void, std::string> ConversationFile::removeUnterminatedTail(const std::uint64_t record_offset) {
    if (descriptor_ < 0) {
        return {};
    }
    if (::ftruncate(descriptor_, static_cast<off_t>(record_offset)) != 0) {
        return std::unexpected(systemError("Could not repair conversation tail"));
    }
    if (::fsync(descriptor_) != 0) {
        return std::unexpected(systemError("Could not sync repaired conversation"));
    }
    file_size_ = record_offset;
    return {};
}

std::expected<ResumedConversation, std::string> ConversationFile::resume() {
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        return std::unexpected("Could not read conversation '" + path_.string() + "'");
    }

    turn_locations_.clear();
    ResumeScan scan;
    std::uint64_t offset = 0;
    std::string line;

    while (std::getline(input, line)) {
        const std::uint64_t record_offset = offset;
        const bool terminated = record_offset + line.size() < file_size_;
        if (!terminated) {
            auto repaired = removeUnterminatedTail(record_offset);
            if (!repaired) return std::unexpected(repaired.error());
            break;
        }
        const std::uint64_t record_length = line.size() + 1;
        offset += record_length;

        auto turn_number = scanRecord(scan, line, record_offset);
        if (!turn_number) return std::unexpected(turn_number.error());
        if (const std::optional<std::uint64_t>& number = *turn_number; number) {
            turn_locations_.push_back({
                .number = *number,
                .offset = record_offset,
                .length = record_length,
            });
        }
    }

    if (!scan.metadata) {
        return std::unexpected("Conversation file is empty");
    }

    ResumedConversation resumed;
    resumed.metadata = std::move(*scan.metadata);
    resumed.next_turn_number = scan.last_turn_number + 1;
    return resumed;
}

std::expected<SavedTurn, std::string> ConversationFile::readTurn(const TurnLocation& location) const {
    auto record = readRecord(path_, {.offset = location.offset, .length = location.length});
    if (!record) return std::unexpected(record.error());
    auto type = json::requiredJsonString(*record, "type");
    if (!type || *type != "turn") {
        return std::unexpected("Conversation turn index points to an invalid record");
    }
    return parseTurn(*record);
}

std::expected<std::vector<SavedTurn>, std::string> ConversationFile::readTurnsBefore(
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a turn index and a byte budget; callers name both.
    const std::size_t cursor, const std::size_t maximum_bytes) const {
    if (maximum_bytes == 0 || turn_locations_.empty()) {
        return std::vector<SavedTurn>{};
    }
    const std::size_t end = std::min(cursor, turn_locations_.size());
    std::size_t begin = end;
    std::uint64_t bytes = 0;
    while (begin > 0) {
        const std::uint64_t next = turn_locations_[begin - 1].length;
        if (bytes != 0 && (bytes >= maximum_bytes || next > maximum_bytes - bytes)) {
            break;
        }
        bytes += next;
        --begin;
    }

    std::vector<SavedTurn> turns;
    turns.reserve(end - begin);
    for (std::size_t index = begin; index < end; ++index) {
        auto turn = readTurn(turn_locations_[index]);
        if (!turn) return std::unexpected(turn.error());
        turns.push_back(std::move(*turn));
    }
    return turns;
}

std::expected<std::vector<ConversationSummary>, std::string> listConversations(const std::filesystem::path& directory) {
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) {
        if (error) {
            return std::unexpected("Could not inspect conversation directory: " + error.message());
        }
        return std::vector<ConversationSummary>{};
    }

    std::vector<ConversationSummary> conversations;
    for (std::filesystem::directory_iterator entries(directory, error), end; !error && entries != end;
         entries.increment(error)) {
        if (!entries->is_regular_file() || entries->path().extension() != ".jsonl") {
            continue;
        }
        auto metadata = readConversationMetadata(entries->path());
        if (!metadata) continue;
        conversations.push_back({
            .metadata = std::move(*metadata),
            .path = entries->path(),
        });
    }
    if (error) {
        return std::unexpected("Could not list conversations: " + error.message());
    }
    std::ranges::sort(conversations, [](const ConversationSummary& left, const ConversationSummary& right) {
        return left.metadata.created_at > right.metadata.created_at;
    });
    return conversations;
}

}  // namespace microgravity
