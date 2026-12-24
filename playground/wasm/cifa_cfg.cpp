#include "CifaBytecode.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cifa {
namespace {

constexpr std::size_t profile_instruction_limit = 2000000;

// Keep this table in sync with the private register bytecode defined in
// CifaBytecode.cpp. The chunk snapshot uses these seven-bit opcode values.
enum Op : unsigned {
    MOVE, LOADI, LOADK, LOADNIL, GETGLOBAL, SETGLOBAL,
    GETTABLE, GETI, GETFIELD, SETTABLE, SETI, SETFIELD, NEWTABLE,
    ADDI, ADDK, SUBK, MULK, MODK, DIVK, IDIVK,
    ADD, SUB, MUL, MOD, DIV, IDIV, BAND, BOR, BXOR, SHL, SHR,
    UNM, BNOT, NOT, LEN, CONCAT, JMP,
    EQ, LT, LE, EQI, LTI, LEI, TEST, CALL, RETURN0, RETURN1, FORLOOP, FORPREP,
    EXTRAARG, TOINT, TOFLOAT, GETINDEX, APPEND, RESERVE, POPBACK, LOADARRAY, CALLGLOBAL1,
    DIVREM, FLOORDIV, CALLSCRIPT, LTK, LEK, MULADD, GETVALUE, COPY
};

const char* const opcode_names[] = {
    "MOVE", "LOADI", "LOADK", "LOADNIL", "GETGLOBAL", "SETGLOBAL",
    "GETTABLE", "GETI", "GETFIELD", "SETTABLE", "SETI", "SETFIELD", "NEWTABLE",
    "ADDI", "ADDK", "SUBK", "MULK", "MODK", "DIVK", "IDIVK",
    "ADD", "SUB", "MUL", "MOD", "DIV", "IDIV", "BAND", "BOR", "BXOR", "SHL", "SHR",
    "UNM", "BNOT", "NOT", "LEN", "CONCAT", "JMP",
    "EQ", "LT", "LE", "EQI", "LTI", "LEI", "TEST", "CALL", "RETURN0", "RETURN1", "FORLOOP", "FORPREP",
    "EXTRAARG", "TOINT", "TOFLOAT", "GETINDEX", "APPEND", "RESERVE", "POPBACK", "LOADARRAY", "CALLGLOBAL1",
    "DIVREM", "FLOORDIV", "CALLSCRIPT", "LTK", "LEK", "MULADD", "GETVALUE", "COPY"
};

void append_json_string(std::string& output, std::string_view value)
{
    output.push_back('"');
    for (const unsigned char character : value) {
        switch (character) {
        case '"': output += "\\\""; break;
        case '\\': output += "\\\\"; break;
        case '\b': output += "\\b"; break;
        case '\f': output += "\\f"; break;
        case '\n': output += "\\n"; break;
        case '\r': output += "\\r"; break;
        case '\t': output += "\\t"; break;
        default:
            if (character < 0x20) output += std::format("\\u{:04x}", static_cast<unsigned>(character));
            else output.push_back(static_cast<char>(character));
            break;
        }
    }
    output.push_back('"');
}

std::string json_string(std::string_view value)
{
    std::string result;
    append_json_string(result, value);
    return result;
}

std::string function_id(std::string_view name, std::size_t arity)
{
    if (name.empty() || name == "<main>") return "root";
    return std::string(name) + "/" + std::to_string(arity);
}

unsigned instruction_opcode(std::uint32_t instruction) { return instruction & 0x7fu; }
unsigned instruction_a(std::uint32_t instruction) { return (instruction >> 7) & 0xffu; }
unsigned instruction_b(std::uint32_t instruction) { return (instruction >> 16) & 0xffu; }
unsigned instruction_c(std::uint32_t instruction) { return (instruction >> 24) & 0xffu; }
unsigned instruction_bx(std::uint32_t instruction) { return (instruction >> 15) & 0x1ffffu; }
unsigned instruction_ax(std::uint32_t instruction) { return instruction >> 7; }
int instruction_sj(std::uint32_t instruction)
{
    return static_cast<int>(instruction_ax(instruction)) - ((1u << 24) - 1u);
}

std::string opcode_name(unsigned opcode)
{
    if (opcode < sizeof(opcode_names) / sizeof(opcode_names[0])) return opcode_names[opcode];
    return "OP" + std::to_string(opcode);
}

std::string instruction_text(std::uint32_t instruction)
{
    const unsigned opcode = instruction_opcode(instruction);
    const std::string name = opcode_name(opcode);
    switch (opcode) {
    case LOADI: case LOADK: case GETGLOBAL: case SETGLOBAL: case LOADARRAY: case CALLSCRIPT:
        return std::format("{} A={} Bx={}", name, instruction_a(instruction), instruction_bx(instruction));
    case JMP:
        return std::format("{} sJ={}", name, instruction_sj(instruction));
    case EXTRAARG:
        return std::format("{} Ax={}", name, instruction_ax(instruction));
    case EQI: case LTI: case LEI:
        return std::format("{} A={} sB={} k={}", name, instruction_a(instruction),
            static_cast<int>(instruction_b(instruction)) - 127, (instruction >> 15) & 1u);
    case ADDI:
        return std::format("{} A={} B={} sC={}", name, instruction_a(instruction),
            instruction_b(instruction), static_cast<int>(instruction_c(instruction)) - 127);
    case EQ: case LT: case LE: case TEST:
        return std::format("{} A={} B={} k={}", name, instruction_a(instruction),
            instruction_b(instruction), (instruction >> 15) & 1u);
    default:
        return std::format("{} A={} B={} C={}", name, instruction_a(instruction),
            instruction_b(instruction), instruction_c(instruction));
    }
}

bool is_condition_opcode(unsigned opcode)
{
    return opcode == EQ || opcode == LT || opcode == LE || opcode == EQI || opcode == LTI
        || opcode == LEI || opcode == TEST || opcode == LTK || opcode == LEK;
}

bool is_return_opcode(unsigned opcode)
{
    return opcode == RETURN0 || opcode == RETURN1;
}

std::size_t jump_target(std::uint32_t instruction, std::size_t pc, std::size_t size)
{
    const std::ptrdiff_t target = static_cast<std::ptrdiff_t>(pc + 1) + instruction_sj(instruction);
    if (target < 0) return 0;
    return std::min<std::size_t>(static_cast<std::size_t>(target), size);
}

struct ParsedConstant {
    enum class Kind { Integer, Number, String, Boolean } kind = Kind::Integer;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string string;
};

struct ParsedProto {
    std::string debug_name;
    unsigned maxstack = 0;
    std::string return_type;
    std::vector<std::string> parameter_types;
    std::vector<std::uint32_t> code;
    std::vector<ParsedConstant> constants;
    std::vector<ParsedProto> children;
};

class ChunkReader {
public:
    explicit ChunkReader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}

    bool parse(ParsedProto& root, std::string& error)
    {
        static constexpr std::uint8_t signature[] = { 0x1b, 'C', 'i', 'f', 'a', 1 };
        if (bytes_.size() < sizeof(signature)
            || !std::equal(std::begin(signature), std::end(signature), bytes_.begin())) {
            error = "invalid Cifa bytecode signature";
            return false;
        }
        position_ = sizeof(signature);
        return read_proto(root, error);
    }

private:
    const std::vector<std::uint8_t>& bytes_;
    std::size_t position_ = 0;

    bool fail(std::string& error, std::string message) const
    {
        error = std::move(message);
        return false;
    }

    bool require(std::size_t count) const
    {
        return position_ <= bytes_.size() && count <= bytes_.size() - position_;
    }

    template <typename T>
    bool read_raw(T& value)
    {
        if (!require(sizeof(T))) return false;
        std::memcpy(&value, bytes_.data() + position_, sizeof(T));
        position_ += sizeof(T);
        return true;
    }

    bool read_u32(std::uint32_t& value) { return read_raw(value); }

    bool read_string(std::string& value)
    {
        std::uint32_t size = 0;
        if (!read_u32(size) || !require(size)) return false;
        value.assign(reinterpret_cast<const char*>(bytes_.data() + position_), size);
        position_ += size;
        return true;
    }

    bool read_proto(ParsedProto& proto, std::string& error)
    {
        if (!read_string(proto.debug_name)) return fail(error, "truncated Cifa Proto name");
        if (!read_u32(proto.maxstack)) return fail(error, "truncated Cifa Proto frame");
        if (!read_string(proto.return_type)) return fail(error, "truncated Cifa Proto return type");

        std::uint32_t count = 0;
        if (!read_u32(count) || count > 100000u) return fail(error, "invalid Cifa Proto parameter count");
        proto.parameter_types.resize(count);
        for (auto& type : proto.parameter_types)
            if (!read_string(type)) return fail(error, "truncated Cifa Proto parameter type");

        if (!read_u32(count) || count > 10000000u) return fail(error, "invalid Cifa Proto code size");
        proto.code.resize(count);
        for (auto& instruction : proto.code)
            if (!read_u32(instruction)) return fail(error, "truncated Cifa Proto code");

        if (!read_u32(count) || count > 10000000u) return fail(error, "invalid Cifa Proto constant count");
        proto.constants.resize(count);
        for (auto& constant : proto.constants) {
            std::uint8_t kind = 0;
            if (!read_raw(kind)) return fail(error, "truncated Cifa Proto constant");
            switch (kind) {
            case 0:
                constant.kind = ParsedConstant::Kind::Integer;
                if (!read_raw(constant.integer)) return fail(error, "truncated Cifa integer constant");
                break;
            case 1:
                constant.kind = ParsedConstant::Kind::Number;
                if (!read_raw(constant.number)) return fail(error, "truncated Cifa number constant");
                break;
            case 2:
                constant.kind = ParsedConstant::Kind::String;
                if (!read_string(constant.string)) return fail(error, "truncated Cifa string constant");
                break;
            case 3: {
                constant.kind = ParsedConstant::Kind::Boolean;
                std::uint8_t value = 0;
                if (!read_raw(value)) return fail(error, "truncated Cifa boolean constant");
                constant.boolean = value != 0;
                break;
            }
            default:
                return fail(error, "unsupported Cifa constant kind");
            }
        }

        if (!read_u32(count) || count > 100000u) return fail(error, "invalid Cifa Proto child count");
        proto.children.resize(count);
        for (auto& child : proto.children)
            if (!read_proto(child, error)) return false;
        return true;
    }
};

struct CfgEdge {
    std::string from;
    std::string to;
    std::string kind;
    std::string label;
    std::size_t from_pc = 0;
    std::size_t to_pc = 0;
};

struct CfgCall {
    std::string target_function;
    std::string name;
    std::size_t arity = 0;
};

struct CfgBlock {
    std::string id;
    std::size_t start = 0;
    std::size_t end = 0;
    std::vector<std::tuple<std::size_t, std::string, std::string>> instructions; // pc, op, text
    std::vector<std::pair<std::size_t, CfgCall>> calls;
};

struct InstructionEdge {
    std::size_t from = 0;
    std::size_t to = 0;
    std::string kind;
    std::string label;
};

} // namespace

std::string CifaBytecode::get_profile_json() const
{
    std::string output = "{\"version\":2,\"enabled\":";
    output += profile_enabled_ ? "true" : "false";
    output += ",\"truncated\":";
    output += profile_truncated_ ? "true" : "false";
    output += ",\"instructionLimit\":" + std::to_string(profile_instruction_limit);
    output += ",\"instructionCount\":" + std::to_string(profile_instruction_count_);
    output += ",\"totalNs\":" + std::to_string(profile_total_ns_);

    auto sorted_keys = [](const auto& values) {
        std::vector<std::string> keys;
        keys.reserve(values.size());
        for (const auto& [key, value] : values) keys.push_back(key);
        std::sort(keys.begin(), keys.end());
        return keys;
    };

    output += ",\"instructions\":[";
    auto keys = sorted_keys(profile_instructions_);
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const auto& key = keys[index];
        const auto& metric = profile_instructions_.at(key);
        const auto separator = key.rfind('#');
        if (index) output += ",";
        output += "{\"key\":" + json_string(key);
        output += ",\"function\":" + json_string(separator == std::string::npos ? key : key.substr(0, separator));
        output += ",\"pc\":" + (separator == std::string::npos ? std::string("0") : key.substr(separator + 1));
        output += ",\"count\":" + std::to_string(metric.count) + ",\"timeNs\":" + std::to_string(metric.time_ns) + "}";
    }
    output += "],\"functions\":[";
    keys = sorted_keys(profile_functions_);
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const auto& key = keys[index];
        const auto& metric = profile_functions_.at(key);
        if (index) output += ",";
        output += "{\"id\":" + json_string(key) + ",\"calls\":" + std::to_string(metric.calls);
        output += ",\"instructions\":" + std::to_string(metric.instructions);
        output += ",\"selfNs\":" + std::to_string(metric.self_ns) + ",\"totalNs\":" + std::to_string(metric.total_ns) + "}";
    }
    output += "],\"edges\":[";
    keys = sorted_keys(profile_edges_);
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const auto& key = keys[index];
        const auto& metric = profile_edges_.at(key);
        const auto separator = key.rfind('#');
        const auto arrow = key.find('>', separator == std::string::npos ? 0 : separator + 1);
        const std::string function = separator == std::string::npos ? key : key.substr(0, separator);
        const std::string from = separator == std::string::npos || arrow == std::string::npos
            ? "0" : key.substr(separator + 1, arrow - separator - 1);
        const std::string to = arrow == std::string::npos ? "0" : key.substr(arrow + 1);
        if (index) output += ",";
        output += "{\"key\":" + json_string(key) + ",\"function\":" + json_string(function);
        output += ",\"fromPc\":" + from + ",\"toPc\":" + to;
        output += ",\"count\":" + std::to_string(metric.count) + ",\"timeNs\":" + std::to_string(metric.time_ns) + "}";
    }
    output += "],\"flames\":[";
    keys = sorted_keys(profile_flames_);
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const auto& key = keys[index];
        const auto& metric = profile_flames_.at(key);
        if (index) output += ",";
        output += "{\"path\":[";
        std::size_t start = 0;
        bool first = true;
        while (start <= key.size()) {
            const auto separator = key.find('\x1f', start);
            const auto end = separator == std::string::npos ? key.size() : separator;
            if (!first) output += ",";
            first = false;
            output += json_string(key.substr(start, end - start));
            if (separator == std::string::npos) break;
            start = separator + 1;
        }
        output += "],\"selfNs\":" + std::to_string(metric.self_ns) + ",\"totalNs\":" + std::to_string(metric.total_ns) + "}";
    }
    output += "]}";
    return output;
}

std::string CifaBytecode::get_cfg_json() const
{
    const auto serialize_errors = [](const auto& errors) {
        std::string output = "[";
        for (std::size_t index = 0; index < errors.size(); ++index) {
            if (index) output += ",";
            const auto& error = errors[index];
            output += "{\"filename\":" + json_string(error.filename);
            output += ",\"line\":" + std::to_string(error.line);
            output += ",\"col\":" + std::to_string(error.col);
            output += ",\"message\":" + json_string(error.message);
            output += ",\"source\":" + json_string(error.has_source_text ? error.source_text : std::string{}) + "}";
        }
        output += "]";
        return output;
    };

    if (!valid()) {
        const auto errors = get_errors();
        std::string message = get_translation_error();
        if (message.empty() && !errors.empty()) message = errors.front().message;
        if (message.empty()) message = "bytecode compilation failed";
        return "{\"version\":2,\"success\":false,\"translationError\":" + json_string(message)
            + ",\"errors\":" + serialize_errors(errors)
            + ",\"entry\":\"root\",\"functions\":[]}";
    }

    ParsedProto root;
    std::string translation_error;
    ChunkReader reader(chunk_);
    if (!reader.parse(root, translation_error)) {
        if (!get_translation_error().empty()) translation_error = get_translation_error();
        return "{\"version\":2,\"success\":false,\"translationError\":" + json_string(translation_error)
            + ",\"errors\":" + serialize_errors(get_errors())
            + ",\"entry\":\"root\",\"functions\":[]}";
    }

    std::vector<const ParsedProto*> protos{&root};
    for (const auto& child : root.children) protos.push_back(&child);

    std::vector<std::string> ids;
    std::vector<std::string> names;
    std::vector<std::size_t> arities;
    ids.reserve(protos.size());
    names.reserve(protos.size());
    arities.reserve(protos.size());
    ids.push_back("root");
    names.push_back("<main>");
    arities.push_back(0);
    for (std::size_t index = 1; index < protos.size(); ++index) {
        const ParsedProto& proto = *protos[index];
        const std::string name = proto.debug_name.empty() ? "function" + std::to_string(index) : proto.debug_name;
        const std::size_t arity = proto.parameter_types.size();
        ids.push_back(function_id(name, arity));
        names.push_back(name);
        arities.push_back(arity);
    }

    std::string output = "{\"version\":2,\"success\":";
    output += valid() ? "true" : "false";
    output += ",\"translationError\":" + json_string(get_translation_error());
    output += ",\"errors\":" + serialize_errors(get_errors());
    output += ",\"entry\":\"root\",\"functions\":[";

    for (std::size_t function_index = 0; function_index < protos.size(); ++function_index) {
        const ParsedProto& proto = *protos[function_index];
        if (function_index) output += ",";
        output += "{\"id\":" + json_string(ids[function_index]) + ",\"name\":" + json_string(names[function_index]);
        output += ",\"arity\":" + std::to_string(arities[function_index]);
        output += ",\"returnType\":" + json_string(proto.return_type);
        output += ",\"parameters\":[";
        for (std::size_t parameter = 0; parameter < proto.parameter_types.size(); ++parameter) {
            if (parameter) output += ",";
            const std::string& type = proto.parameter_types[parameter];
            output += json_string(type.empty() ? "arg" + std::to_string(parameter + 1)
                                               : type + " arg" + std::to_string(parameter + 1));
        }
        output += "],\"root\":" + std::string(function_index == 0 ? "true" : "false");
        output += ",\"source\":{\"file\":\"\",\"line\":0,\"col\":0,\"text\":\"\",\"node\":\"\"},";

        const std::size_t code_size = proto.code.size();
        std::vector<bool> paired_jump(code_size, false);
        for (std::size_t pc = 0; pc + 1 < code_size; ++pc) {
            const unsigned opcode = instruction_opcode(proto.code[pc]);
            if ((is_condition_opcode(opcode) || opcode == FORPREP || opcode == FORLOOP)
                && instruction_opcode(proto.code[pc + 1]) == JMP) {
                paired_jump[pc + 1] = true;
            }
        }

        std::vector<InstructionEdge> instruction_edges;
        auto add_instruction_edge = [&](std::size_t from, std::size_t to, std::string kind, std::string label) {
            instruction_edges.push_back({from, to, std::move(kind), std::move(label)});
        };

        for (std::size_t pc = 0; pc < code_size; ++pc) {
            const std::uint32_t instruction = proto.code[pc];
            const unsigned opcode = instruction_opcode(instruction);
            const bool has_paired_jump = pc + 1 < code_size && paired_jump[pc + 1];
            if (is_condition_opcode(opcode) && has_paired_jump) {
                add_instruction_edge(pc, pc + 2, "true", "true");
                add_instruction_edge(pc, jump_target(proto.code[pc + 1], pc + 1, code_size), "false", "false");
            } else if (opcode == FORPREP && has_paired_jump) {
                add_instruction_edge(pc, pc + 2, "true", "enter");
                add_instruction_edge(pc, jump_target(proto.code[pc + 1], pc + 1, code_size), "false", "exit");
            } else if (opcode == FORLOOP && has_paired_jump) {
                const auto back_target = jump_target(proto.code[pc + 1], pc + 1, code_size);
                add_instruction_edge(pc, back_target, back_target <= pc ? "back" : "loop", "");
                add_instruction_edge(pc, pc + 2, "false", "exit");
            } else if (opcode == JMP && !paired_jump[pc]) {
                const auto target = jump_target(instruction, pc, code_size);
                add_instruction_edge(pc, target, target <= pc ? "back" : "jump", "");
            } else if (is_return_opcode(opcode)) {
                add_instruction_edge(pc, code_size, "return", "");
            } else if (paired_jump[pc]) {
                // The JMP paired with a condition/loop instruction is consumed by it.
            } else if (pc + 1 < code_size) {
                add_instruction_edge(pc, pc + 1, "fallthrough", "");
            }
        }

        std::vector<bool> leaders(code_size, false);
        if (code_size > 0) leaders[0] = true;
        for (const auto& edge : instruction_edges)
            if (edge.kind != "fallthrough" && edge.to < code_size) leaders[edge.to] = true;
        for (std::size_t pc = 0; pc < code_size; ++pc) {
            const unsigned opcode = instruction_opcode(proto.code[pc]);
            if (paired_jump[pc]) continue;
            const bool paired_branch = (is_condition_opcode(opcode) || opcode == FORPREP || opcode == FORLOOP)
                && pc + 1 < code_size && instruction_opcode(proto.code[pc + 1]) == JMP;
            if (paired_branch) {
                if (pc + 2 < code_size) leaders[pc + 2] = true;
            } else if (opcode == JMP || is_return_opcode(opcode)) {
                if (pc + 1 < code_size) leaders[pc + 1] = true;
            }
        }

        std::vector<CfgBlock> blocks;
        for (std::size_t start = 0; start < code_size;) {
            if (!leaders[start]) { ++start; continue; }
            std::size_t end = start + 1;
            while (end < code_size && !leaders[end]) ++end;
            CfgBlock block;
            block.id = "b" + std::to_string(blocks.size());
            block.start = start;
            block.end = end;
            for (std::size_t pc = start; pc < end; ++pc) {
                const std::uint32_t instruction = proto.code[pc];
                block.instructions.emplace_back(pc, opcode_name(instruction_opcode(instruction)),
                    instruction_text(instruction));
                if (instruction_opcode(instruction) == CALLSCRIPT) {
                    const unsigned child = instruction_bx(instruction);
                    if (child < root.children.size() && child + 1 < ids.size()) {
                        block.calls.emplace_back(pc, CfgCall{ids[child + 1], names[child + 1], arities[child + 1]});
                    }
                }
            }
            blocks.push_back(std::move(block));
            start = end;
        }

        auto block_for_pc = [&blocks](std::size_t pc) -> std::string {
            for (const auto& block : blocks)
                if (pc >= block.start && pc < block.end) return block.id;
            return "exit";
        };

        std::vector<CfgEdge> edges;
        std::unordered_set<std::string> seen_edges;
        for (const auto& edge : instruction_edges) {
            const std::string from = block_for_pc(edge.from);
            const std::string to = edge.to >= code_size ? "exit" : block_for_pc(edge.to);
            if (from == "exit" || from == to) continue;
            const std::string key = from + ">" + to + "#" + std::to_string(edge.from) + ">"
                + std::to_string(edge.to) + "#" + edge.kind;
            if (!seen_edges.insert(key).second) continue;
            edges.push_back({from, to, edge.kind, edge.label, edge.from, edge.to});
        }

        output += "\"blocks\":[";
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            const auto& block = blocks[index];
            if (index) output += ",";
            output += "{\"id\":" + json_string(block.id) + ",\"start\":" + std::to_string(block.start);
            output += ",\"end\":" + std::to_string(block.end);
            output += ",\"synthetic\":false,\"labels\":[],\"instructions\":[";
            for (std::size_t item = 0; item < block.instructions.size(); ++item) {
                if (item) output += ",";
                const auto& [pc, op, text] = block.instructions[item];
                output += "{\"pc\":" + std::to_string(pc) + ",\"op\":" + json_string(op);
                output += ",\"text\":" + json_string(text);
                output += ",\"source\":{\"file\":\"\",\"line\":0,\"col\":0,\"text\":\"\",\"node\":\"\"}";
                const auto call = std::find_if(block.calls.begin(), block.calls.end(),
                    [&](const auto& value) { return value.first == pc; });
                if (call != block.calls.end()) {
                    output += ",\"call\":{\"targetFunction\":" + json_string(call->second.target_function);
                    output += ",\"name\":" + json_string(call->second.name);
                    output += ",\"arity\":" + std::to_string(call->second.arity) + "}";
                }
                output += "}";
            }
            output += "]}";
        }
        if (!blocks.empty()) output += ",";
        output += "{\"id\":\"exit\",\"start\":" + std::to_string(code_size)
            + ",\"end\":" + std::to_string(code_size)
            + ",\"synthetic\":true,\"labels\":[],\"instructions\":[]}],\"edges\":[";
        for (std::size_t index = 0; index < edges.size(); ++index) {
            const auto& edge = edges[index];
            if (index) output += ",";
            output += "{\"from\":" + json_string(edge.from) + ",\"to\":" + json_string(edge.to);
            output += ",\"fromPc\":" + std::to_string(edge.from_pc) + ",\"toPc\":" + std::to_string(edge.to_pc);
            output += ",\"kind\":" + json_string(edge.kind) + ",\"label\":" + json_string(edge.label) + "}";
        }
        output += "],\"entryBlock\":" + json_string(blocks.empty() ? "" : blocks.front().id) + "}";
    }

    output += "]}";
    return output;
}

} // namespace cifa