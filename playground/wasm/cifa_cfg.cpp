#include "CifaBytecode.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cifa {
namespace {

constexpr std::size_t profile_instruction_limit = 2000000;
const char* const lua_opcode_names[] = {
    "MOVE", "LOADI", "LOADF", "LOADK", "LOADKX", "LOADFALSE", "LFALSESKIP", "LOADTRUE", "LOADNIL",
    "GETUPVAL", "SETUPVAL", "GETTABUP", "GETTABLE", "GETI", "GETFIELD",
    "SETTABUP", "SETTABLE", "SETI", "SETFIELD", "NEWTABLE", "SELF",
    "ADDI", "ADDK", "SUBK", "MULK", "MODK", "POWK", "DIVK", "IDIVK",
    "BANDK", "BORK", "BXORK", "SHRI", "SHLI",
    "ADD", "SUB", "MUL", "MOD", "POW", "DIV", "IDIV", "BAND", "BOR", "BXOR", "SHL", "SHR",
    "MMBIN", "MMBINI", "MMBINK", "UNM", "BNOT", "NOT", "LEN", "CONCAT", "CLOSE", "TBC", "JMP",
    "EQ", "LT", "LE", "EQK", "EQI", "LTI", "LEI", "GTI", "GEI", "TEST", "TESTSET",
    "CALL", "TAILCALL", "RETURN", "RETURN0", "RETURN1", "FORLOOP", "FORPREP",
    "TFORPREP", "TFORCALL", "TFORLOOP", "SETLIST", "CLOSURE", "VARARG", "VARARGPREP", "EXTRAARG"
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

std::string profile_function_id(std::string_view name, std::size_t arity)
{
    return function_id(name, arity);
}

unsigned instruction_opcode(std::uint32_t instruction) { return instruction & 0x7fu; }
unsigned instruction_a(std::uint32_t instruction) { return (instruction >> 7) & 0xffu; }
unsigned instruction_b(std::uint32_t instruction) { return (instruction >> 16) & 0xffu; }
unsigned instruction_c(std::uint32_t instruction) { return (instruction >> 24) & 0xffu; }
unsigned instruction_bx(std::uint32_t instruction) { return (instruction >> 15) & 0x1ffffu; }
unsigned instruction_ax(std::uint32_t instruction) { return instruction >> 7; }
int instruction_sj(std::uint32_t instruction) { return static_cast<int>(instruction_ax(instruction)) - ((1 << 24) - 1); }

std::string opcode_name(unsigned opcode)
{
    return opcode < std::size(lua_opcode_names) ? lua_opcode_names[opcode] : "OP" + std::to_string(opcode);
}

std::string instruction_text(std::uint32_t instruction)
{
    const unsigned opcode = instruction_opcode(instruction);
    const std::string name = opcode_name(opcode);
    switch (opcode) {
    case 1: case 2: case 3: case 4: case 79:
        return std::format("{} A={} Bx={}", name, instruction_a(instruction), instruction_bx(instruction));
    case 68: case 69: case 76: case 78: case 80:
        return std::format("{} A={} B={} C={}", name, instruction_a(instruction), instruction_b(instruction), instruction_c(instruction));
    case 56: case 77:
        return std::format("{} sJ={}", name, instruction_sj(instruction));
    case 82:
        return std::format("{} Ax={}", name, instruction_ax(instruction));
    default:
        return std::format("{} A={} B={} C={}", name, instruction_a(instruction), instruction_b(instruction), instruction_c(instruction));
    }
}

bool is_condition_opcode(unsigned opcode)
{
    return (opcode >= 57 && opcode <= 67);
}

bool is_terminal_opcode(unsigned opcode)
{
    return opcode == 56 || opcode == 69 || opcode == 70 || opcode == 71 || opcode == 72;
}

bool is_return_opcode(unsigned opcode)
{
    return opcode == 70 || opcode == 71 || opcode == 72;
}

std::size_t jump_target(unsigned opcode, std::size_t pc, std::uint32_t instruction, std::size_t size)
{
    std::ptrdiff_t target = static_cast<std::ptrdiff_t>(pc + 1);
    if (opcode == 56 || opcode == 77) target += instruction_sj(instruction);
    else if (opcode == 74 || opcode == 75) target += instruction_bx(instruction);
    else if (opcode == 73) target -= instruction_bx(instruction);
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
    unsigned params = 0;
    unsigned maxstack = 0;
    std::vector<std::uint32_t> code;
    std::vector<ParsedConstant> constants;
    std::vector<std::pair<bool, unsigned>> upvalues;
    std::vector<ParsedProto> children;
};

class ChunkReader {
public:
    explicit ChunkReader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}

    bool parse(ParsedProto& root, std::string& error)
    {
        if (bytes_.size() < 12 || !std::equal(bytes_.begin(), bytes_.begin() + 4, std::string_view("\x1bLua", 4).begin())) {
            error = "invalid Lua bytecode signature";
            return false;
        }
        position_ = 12;
        if (!read_byte() || !read_byte() || !read_byte()) return fail(error, "invalid Lua numeric layout");
        std::int64_t magic = 0;
        if (!read_raw(magic) || magic != 0x5678) return fail(error, "invalid Lua endianness marker");
        double number = 0;
        if (!read_raw(number)) return fail(error, "invalid Lua number marker");
        if (!read_byte()) return fail(error, "invalid Lua format marker");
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

    bool require(std::size_t count) const { return count <= bytes_.size() - std::min(position_, bytes_.size()); }

    bool read_byte(std::uint8_t& value)
    {
        if (!require(1)) return false;
        value = bytes_[position_++];
        return true;
    }

    unsigned read_byte()
    {
        std::uint8_t value = 0;
        return read_byte(value) ? value : 0xffffffffu;
    }

    template <typename T>
    bool read_raw(T& value)
    {
        if (!require(sizeof(T))) return false;
        std::memcpy(&value, bytes_.data() + position_, sizeof(T));
        position_ += sizeof(T);
        return true;
    }

    bool read_size(std::size_t& value)
    {
        value = 0;
        unsigned shift = 0;
        while (true) {
            std::uint8_t byte = 0;
            if (!read_byte(byte)) return false;
            value |= static_cast<std::size_t>(byte & 0x7fu) << shift;
            if ((byte & 0x80u) == 0) return true;
            shift += 7;
            if (shift >= sizeof(std::size_t) * 8) return false;
        }
    }

    bool read_string(std::string& value)
    {
        std::size_t size = 0;
        if (!read_size(size)) return false;
        if (size == 0) {
            value.clear();
            return true;
        }
        if (!require(size)) return false;
        value.assign(reinterpret_cast<const char*>(bytes_.data() + position_), size - 1);
        position_ += size;
        return true;
    }

    bool read_proto(ParsedProto& proto, std::string& error)
    {
        std::string text;
        if (!read_string(text)) return fail(error, "truncated Proto source");
        std::size_t linedefined = 0, lastline = 0, code_size = 0, constant_size = 0, upvalue_size = 0, child_size = 0;
        std::uint8_t vararg = 0;
        if (!read_size(linedefined) || !read_size(lastline)) return fail(error, "truncated Proto lines");
        std::uint8_t params = 0, maxstack = 0;
        if (!read_byte(params) || !read_byte(vararg) || !read_byte(maxstack)) return fail(error, "truncated Proto frame");
        proto.params = params;
        proto.maxstack = maxstack;
        if (!read_size(code_size) || code_size > 10000000 || !require(code_size * sizeof(std::uint32_t)))
            return fail(error, "invalid Proto code size");
        proto.code.resize(code_size);
        for (auto& instruction : proto.code) if (!read_raw(instruction)) return fail(error, "truncated Proto code");

        if (!read_size(constant_size) || constant_size > 10000000) return fail(error, "invalid Proto constant size");
        proto.constants.reserve(constant_size);
        for (std::size_t index = 0; index < constant_size; ++index) {
            std::uint8_t kind = 0;
            if (!read_byte(kind)) return fail(error, "truncated Proto constant");
            ParsedConstant constant;
            if (kind == 0x03) {
                constant.kind = ParsedConstant::Kind::Integer;
                if (!read_raw(constant.integer)) return fail(error, "truncated integer constant");
            } else if (kind == 0x13) {
                constant.kind = ParsedConstant::Kind::Number;
                if (!read_raw(constant.number)) return fail(error, "truncated number constant");
            } else if (kind == 0x04) {
                constant.kind = ParsedConstant::Kind::String;
                if (!read_string(constant.string)) return fail(error, "truncated string constant");
            } else if (kind == 0x01 || kind == 0x11) {
                constant.kind = ParsedConstant::Kind::Boolean;
                constant.boolean = kind == 0x11;
            } else return fail(error, "unsupported Proto constant kind");
            proto.constants.push_back(std::move(constant));
        }

        if (!read_size(upvalue_size) || upvalue_size > 1000000) return fail(error, "invalid Proto upvalue size");
        for (std::size_t index = 0; index < upvalue_size; ++index) {
            std::uint8_t instack = 0, slot = 0, kind = 0;
            if (!read_byte(instack) || !read_byte(slot) || !read_byte(kind)) return fail(error, "truncated Proto upvalue");
            proto.upvalues.emplace_back(instack != 0, slot);
        }
        if (!read_size(child_size) || child_size > 1000000) return fail(error, "invalid Proto child size");
        proto.children.resize(child_size);
        for (auto& child : proto.children) if (!read_proto(child, error)) return false;

        std::size_t lineinfo = 0, abslineinfo = 0, locvars = 0, upvalue_names = 0;
        if (!read_size(lineinfo) || !read_size(abslineinfo) || !read_size(locvars) || !read_size(upvalue_names))
            return fail(error, "truncated Proto debug tables");
        for (std::size_t index = 0; index < upvalue_names; ++index) if (!read_string(text)) return fail(error, "truncated Proto upvalue name");
        return true;
    }
};

struct CfgEdge {
    std::string from, to, kind, label;
    std::size_t from_pc = 0, to_pc = 0;
};

struct CfgBlock {
    std::string id;
    std::size_t start = 0, end = 0;
    std::vector<std::string> labels;
    std::vector<std::pair<std::size_t, std::string>> instructions;
    std::vector<std::pair<std::size_t, std::string>> calls;
};

}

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
        output += (index ? "," : "") + json_string("x").substr(0, 0);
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
        output += (index ? "," : "");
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
        const std::string from = separator == std::string::npos || arrow == std::string::npos ? "0" : key.substr(separator + 1, arrow - separator - 1);
        const std::string to = arrow == std::string::npos ? "0" : key.substr(arrow + 1);
        output += (index ? "," : "");
        output += "{\"key\":" + json_string(key) + ",\"function\":" + json_string(function);
        output += ",\"fromPc\":" + from + ",\"toPc\":" + to;
        output += ",\"count\":" + std::to_string(metric.count) + ",\"timeNs\":" + std::to_string(metric.time_ns) + "}";
    }
    output += "],\"flames\":[";
    keys = sorted_keys(profile_flames_);
    for (std::size_t index = 0; index < keys.size(); ++index) {
        const auto& key = keys[index];
        const auto& metric = profile_flames_.at(key);
        output += (index ? "," : "") + std::string("{\"path\":[");
        std::size_t start = 0;
        bool first = true;
        while (start <= key.size()) {
            const auto separator = key.find('\x1f', start);
            const auto end = separator == std::string::npos ? key.size() : separator;
            output += (first ? "" : ",") + json_string(key.substr(start, end - start));
            first = false;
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
    std::string translation_error;
    ParsedProto root;
    ChunkReader reader(chunk_);
    if (!reader.parse(root, translation_error)) {
        return "{\"version\":2,\"success\":false,\"translationError\":" + json_string(translation_error)
            + ",\"errors\":[],\"entry\":\"root\",\"functions\":[]}";
    }

    std::vector<std::pair<std::string, std::size_t>> catalog;
    for (const auto& [name, overloads] : functions2)
        for (const auto& [arity, function] : overloads) catalog.emplace_back(name, arity);

    std::vector<ParsedProto*> protos{&root};
    std::vector<std::string> ids{"root"};
    std::vector<std::string> names{"<main>"};
    std::vector<std::size_t> arities{0};
    for (std::size_t index = 0; index < root.children.size(); ++index) {
        auto& child = root.children[index];
        std::string name = index < catalog.size() ? catalog[index].first : "function" + std::to_string(index + 1);
        const std::size_t arity = index < catalog.size() ? catalog[index].second : child.params;
        protos.push_back(&child);
        names.push_back(name);
        arities.push_back(arity);
        ids.push_back(function_id(name, arity));
    }

    std::string output = "{\"version\":2,\"success\":";
    output += valid() ? "true" : "false";
    output += ",\"translationError\":" + json_string(get_translation_error());
    output += ",\"errors\":[";
    const auto errors = get_errors();
    for (std::size_t index = 0; index < errors.size(); ++index) {
        const auto& error = errors[index];
        output += (index ? "," : "");
        output += "{\"filename\":" + json_string(error.filename) + ",\"line\":" + std::to_string(error.line);
        output += ",\"col\":" + std::to_string(error.col) + ",\"message\":" + json_string(error.message);
        output += ",\"source\":" + json_string(error.has_source_text ? error.source_text : std::string{}) + "}";
    }
    output += "],\"entry\":\"root\",\"functions\":[";

    std::unordered_map<unsigned, std::string> root_functions;

    for (std::size_t function_index = 0; function_index < protos.size(); ++function_index) {
        const ParsedProto& proto = *protos[function_index];
        output += (function_index ? "," : "");
        output += "{\"id\":" + json_string(ids[function_index]) + ",\"name\":" + json_string(names[function_index]);
        output += ",\"arity\":" + std::to_string(arities[function_index]) + ",\"returnType\":\"\",\"parameters\":[";
        for (std::size_t parameter = 0; parameter < proto.params; ++parameter)
            output += (parameter ? "," : "") + json_string("arg" + std::to_string(parameter + 1));
        output += "],\"root\":" + std::string(function_index == 0 ? "true" : "false");
        output += ",\"source\":{\"file\":\"\",\"line\":0,\"col\":0,\"text\":\"\",\"node\":\"\"},";

        std::unordered_map<unsigned, std::string> register_functions = function_index == 0
            ? std::unordered_map<unsigned, std::string>{} : root_functions;
        for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
            const auto instruction = proto.code[pc];
            const unsigned opcode = instruction_opcode(instruction);
            if (opcode == 79) {
                const unsigned child = instruction_bx(instruction);
                if (child + 1 < ids.size()) register_functions[instruction_a(instruction)] = ids[child + 1];
            } else if (opcode == 9) {
                const unsigned upvalue = instruction_b(proto.code[pc]);
                if (upvalue < proto.upvalues.size() && proto.upvalues[upvalue].first) {
                    const unsigned source_register = proto.upvalues[upvalue].second;
                    const auto source = root_functions.find(source_register);
                    if (source != root_functions.end()) register_functions[instruction_a(proto.code[pc])] = source->second;
                }
            } else if (opcode == 11) {
                const unsigned constant = instruction_c(instruction);
                if (constant < proto.constants.size() && proto.constants[constant].kind == ParsedConstant::Kind::String) {
                    const std::string& key = proto.constants[constant].string;
                    const auto separator = key.rfind('\x1f');
                    if (separator != std::string::npos) {
                        std::size_t arity = 0;
                        const auto tail = std::string_view(key).substr(separator + 1);
                        std::from_chars(tail.data(), tail.data() + tail.size(), arity);
                        register_functions[instruction_a(instruction)] = function_id(key.substr(0, separator), arity);
                    }
                }
            }
        }

        if (function_index == 0) root_functions = register_functions;

        std::vector<bool> leaders(proto.code.size(), false);
        if (!proto.code.empty()) leaders[0] = true;
        for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
            const unsigned opcode = instruction_opcode(proto.code[pc]);
            if (opcode == 56 || opcode == 73 || opcode == 74 || opcode == 75 || opcode == 77) {
                const auto target = jump_target(opcode, pc, proto.code[pc], proto.code.size());
                if (target < proto.code.size()) leaders[target] = true;
            }
            if (is_terminal_opcode(opcode) || is_condition_opcode(opcode)) {
                if (pc + 1 < proto.code.size()) leaders[pc + 1] = true;
            }
        }

        std::vector<CfgBlock> blocks;
        for (std::size_t start = 0; start < proto.code.size();) {
            if (!leaders[start]) {
                ++start;
                continue;
            }
            std::size_t end = start + 1;
            while (end < proto.code.size() && !leaders[end]) ++end;
            CfgBlock block;
            block.id = "b" + std::to_string(blocks.size());
            block.start = start;
            block.end = end;
            for (std::size_t pc = start; pc < end; ++pc) {
                const unsigned opcode = instruction_opcode(proto.code[pc]);
                block.instructions.emplace_back(pc, instruction_text(proto.code[pc]));
                if (opcode == 68) {
                    const unsigned call_register = instruction_a(proto.code[pc]);
                    const auto found = register_functions.find(call_register);
                    if (found != register_functions.end()) {
                        block.calls.emplace_back(pc, found->second);
                    } else {
                        for (std::size_t previous = pc; previous-- > 0;) {
                            const auto previous_instruction = proto.code[previous];
                            const unsigned previous_opcode = instruction_opcode(previous_instruction);
                            if (instruction_a(previous_instruction) != call_register) continue;
                            if (previous_opcode == 11) {
                                const unsigned constant_index = instruction_c(previous_instruction);
                                if (constant_index < proto.constants.size()
                                    && proto.constants[constant_index].kind == ParsedConstant::Kind::String) {
                                    const auto separator = proto.constants[constant_index].string.rfind('\x1f');
                                    if (separator != std::string::npos) {
                                        std::size_t target_arity = 0;
                                        const auto tail = std::string_view(proto.constants[constant_index].string).substr(separator + 1);
                                        std::from_chars(tail.data(), tail.data() + tail.size(), target_arity);
                                        block.calls.emplace_back(pc, function_id(
                                            proto.constants[constant_index].string.substr(0, separator), target_arity));
                                        break;
                                    }
                                }
                            } else if (previous_opcode == 79) {
                                const unsigned child = instruction_bx(previous_instruction);
                                if (child + 1 < ids.size()) block.calls.emplace_back(pc, ids[child + 1]);
                                break;
                            } else if (previous_opcode == 9) {
                                const unsigned upvalue = instruction_b(previous_instruction);
                                if (upvalue < proto.upvalues.size() && proto.upvalues[upvalue].first) {
                                    const auto source = root_functions.find(proto.upvalues[upvalue].second);
                                    if (source != root_functions.end()) block.calls.emplace_back(pc, source->second);
                                }
                                break;
                            }
                        }
                    }
                }
            }
            blocks.push_back(std::move(block));
            start = end;
        }

        std::vector<CfgEdge> edges;
        auto add_edge = [&](std::size_t from_pc, std::size_t to_pc, std::string kind, std::string label) {
            auto block_for_pc = [&](std::size_t pc) -> std::string {
                for (const auto& block : blocks) if (pc >= block.start && pc < block.end) return block.id;
                return "exit";
            };
            edges.push_back({block_for_pc(from_pc), to_pc >= proto.code.size() ? "exit" : block_for_pc(to_pc),
                std::move(kind), std::move(label), from_pc, to_pc});
        };

        for (const auto& block : blocks) {
            bool terminated = false;
            for (std::size_t pc = block.start; pc < block.end; ++pc) {
                const unsigned opcode = instruction_opcode(proto.code[pc]);
                if (opcode == 56) {
                    const auto target = jump_target(opcode, pc, proto.code[pc], proto.code.size());
                    if (pc > block.start && is_condition_opcode(instruction_opcode(proto.code[pc - 1]))) {
                        add_edge(pc - 1, target, "true", "true");
                        add_edge(pc - 1, pc + 1, "false", "false");
                    } else add_edge(pc, target, "jump", "");
                    terminated = true;
                    break;
                }
                if (opcode == 73 || opcode == 74 || opcode == 75 || opcode == 77) {
                    const auto target = jump_target(opcode, pc, proto.code[pc], proto.code.size());
                    add_edge(pc, target, opcode == 73 || opcode == 77 ? "back" : "loop", "");
                    if (pc + 1 < proto.code.size()) add_edge(pc, pc + 1, "fallthrough", "");
                    terminated = true;
                    break;
                }
                if (is_return_opcode(opcode)) {
                    add_edge(pc, proto.code.size(), "return", "");
                    terminated = true;
                    break;
                }
            }
            if (!terminated && block.end < proto.code.size()) add_edge(block.end - 1, block.end, "fallthrough", "");
        }

        output += "\"blocks\":[";
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            const auto& block = blocks[index];
            output += (index ? "," : "");
            output += "{\"id\":" + json_string(block.id) + ",\"start\":" + std::to_string(block.start);
            output += ",\"end\":" + std::to_string(block.end) + ",\"synthetic\":false,\"labels\":[],\"instructions\":[";
            for (std::size_t item = 0; item < block.instructions.size(); ++item) {
                const auto& [pc, text] = block.instructions[item];
                output += (item ? "," : "");
                output += "{\"pc\":" + std::to_string(pc) + ",\"text\":" + json_string(text);
                const auto call = std::find_if(block.calls.begin(), block.calls.end(),
                    [&](const auto& value) { return value.first == pc; });
                if (call != block.calls.end()) {
                    const auto target = std::find(ids.begin(), ids.end(), call->second);
                    const std::string target_name = target == ids.end() ? call->second : names[target - ids.begin()];
                    output += ",\"call\":{\"targetFunction\":" + json_string(call->second);
                    output += ",\"name\":" + json_string(target_name) + ",\"arity\":0}";
                }
                output += "}";
            }
            output += "]}";
        }
        output += ",{\"id\":\"exit\",\"start\":" + std::to_string(proto.code.size());
        output += ",\"end\":" + std::to_string(proto.code.size()) + ",\"synthetic\":true,\"labels\":[],\"instructions\":[]}],\"edges\":[";
        for (std::size_t index = 0; index < edges.size(); ++index) {
            const auto& edge = edges[index];
            output += (index ? "," : "");
            output += "{\"from\":" + json_string(edge.from) + ",\"to\":" + json_string(edge.to);
            output += ",\"fromPc\":" + std::to_string(edge.from_pc) + ",\"toPc\":" + std::to_string(edge.to_pc);
            output += ",\"kind\":" + json_string(edge.kind) + ",\"label\":" + json_string(edge.label) + "}";
        }
        output += "],\"entryBlock\":\"b0\"}";
    }
    output += "]}";
    return output;
}

} // namespace cifa
