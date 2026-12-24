#pragma once

#include "Cifa.h"

#include <cstdint>
#include <memory>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

namespace cifa {

struct Proto;
struct Program;

// Compiles Cifa's checked AST to private register bytecode. The interpreter
// executes the linked program directly, without a JIT or Lua dependency.
class CifaBytecode : public Cifa {
public:
    CifaBytecode();
    ~CifaBytecode() = default;

    CifaBytecode(const CifaBytecode&) = delete;
    CifaBytecode& operator=(const CifaBytecode&) = delete;

    bool compile_script(std::string script);
    bool compile_file(const std::string& filename);
    Object run(const std::string& entry_label = {});
    Object run_script(std::string script);
    Object run_file(const std::string& filename);

    bool valid() const { return program_ != nullptr && translation_error_.empty(); }
    const std::string& get_translation_error() const { return translation_error_; }
    std::string get_runtime_error() const { return runtime_error_; }
    std::string get_cfg_json() const;
    std::string get_profile_json() const;
    void set_profiling_enabled(bool enabled);
    bool is_profiling_enabled() const { return profile_enabled_; }
    void reset_profile();
    bool has_runtime_error() const { return !runtime_error_.empty(); }
    bool is_exit_requested() const { return Cifa::is_exit_requested(); }
    // Diagnostic snapshot of the compiler output, before runtime linking.
    const std::vector<std::uint8_t>& emitted_chunk() const { return chunk_; }

private:
    friend class BytecodeVm;
    class FunctionCompiler;

    struct ProfileMetric
    {
        std::size_t count = 0;
        std::uint64_t time_ns = 0;
    };
    struct ProfileFunctionMetric
    {
        std::size_t calls = 0;
        std::size_t instructions = 0;
        std::uint64_t self_ns = 0;
        std::uint64_t total_ns = 0;
    };
    struct ProfileFlameMetric
    {
        std::uint64_t self_ns = 0;
        std::uint64_t total_ns = 0;
    };

    void profile_lua_tick(const std::string& function_id, std::size_t pc,
        std::vector<std::string> stack, std::uint64_t now_ns);
    void profile_lua_record(std::uint64_t now_ns, const std::string* next_function = nullptr,
        std::size_t next_pc = 0, const std::vector<std::string>* next_stack = nullptr);
    void profile_lua_finish(std::uint64_t now_ns);

    bool emit_chunk();
    Object execute_chunk();
    std::shared_ptr<Proto> compile_program(std::vector<std::uint8_t>& chunk, std::string& error) const;

    const std::type_info& builtin_floor_;
    const std::type_info& builtin_format_;
    const std::type_info& builtin_size_;
    const std::type_info& builtin_type_;
    const std::type_info& builtin_to_string_;
    std::string translation_error_;
    std::string runtime_error_;
    std::vector<std::uint8_t> chunk_;
    std::shared_ptr<Program> program_;
    bool profile_enabled_ = false;
    bool profile_pending_ = false;
    bool profile_truncated_ = false;
    std::size_t profile_instruction_count_ = 0;
    std::uint64_t profile_total_ns_ = 0;
    std::uint64_t profile_last_ns_ = 0;
    std::string profile_last_function_;
    std::size_t profile_last_pc_ = 0;
    std::vector<std::string> profile_last_stack_;
    std::unordered_map<std::string, ProfileMetric> profile_instructions_;
    std::unordered_map<std::string, ProfileMetric> profile_edges_;
    std::unordered_map<std::string, ProfileFunctionMetric> profile_functions_;
    std::unordered_map<std::string, ProfileFlameMetric> profile_flames_;
};

} // namespace cifa
