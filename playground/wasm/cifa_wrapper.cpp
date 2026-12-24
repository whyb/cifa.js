#include <emscripten/bind.h>
#include <emscripten.h>
#include "CifaBytecode.h"
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#define dup _dup
#define dup2 _dup2
#define close _close
#define fileno _fileno
#else
#include <unistd.h>
#endif

using namespace emscripten;
using namespace cifa;

// 在 C 层重定向 stdout（std::print/printf 写入的是 stdout，不是 std::cout）
// 用于捕获 print/println 的输出到 result.output
class StdoutCapture {
public:
    StdoutCapture() {
        fflush(stdout);
        saved_fd_ = dup(fileno(stdout));
        tmp_ = tmpfile();
        if (!tmp_) {
            tmp_ = std::fopen("/tmp/cifa_stdout.tmp", "w+");
        }
        if (tmp_) {
            dup2(fileno(tmp_), fileno(stdout));
        }
    }

    ~StdoutCapture() {
        restore();
    }

    // 恢复原始 stdout 并返回捕获到的输出
    std::string finish() {
        std::string out = str();
        restore();
        return out;
    }

    // 获取当前捕获到的输出（不恢复 stdout）
    std::string str() {
        if (!tmp_) return "";
        fflush(stdout);
        fflush(tmp_);
        fseek(tmp_, 0, SEEK_END);
        long size = ftell(tmp_);
        fseek(tmp_, 0, SEEK_SET);
        std::string s;
        if (size > 0) {
            s.resize(static_cast<size_t>(size));
            size_t n = fread(s.data(), 1, static_cast<size_t>(size), tmp_);
            s.resize(n);
        }
        return s;
    }

private:
    void restore() {
        if (restored_) return;
        if (tmp_) {
            fflush(stdout);
            if (saved_fd_ >= 0) {
                dup2(saved_fd_, fileno(stdout));
            }
            fclose(tmp_);
            tmp_ = nullptr;
        }
        if (saved_fd_ >= 0) {
            close(saved_fd_);
            saved_fd_ = -1;
        }
        restored_ = true;
    }

    int saved_fd_ = -1;
    FILE* tmp_ = nullptr;
    bool restored_ = false;
};

// 将捕获的输出逐行输出到浏览器控制台，保留原本的 console.log 行为
static void logToConsole(const std::string& text) {
    if (text.empty()) return;
    size_t start = 0;
    while (true) {
        size_t pos = text.find('\n', start);
        std::string line = (pos == std::string::npos)
            ? text.substr(start)
            : text.substr(start, pos - start);
        EM_ASM({ console.log(UTF8ToString($0)); }, line.c_str());
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
}

// 错误信息结构体（用于导出到 JS）
struct JsErrorMessage {
    std::string filename;
    size_t line;
    size_t col;
    std::string message;
    std::string source;    // 出错行源码文本（引擎提供时才有）
};

// 执行结果结构体
struct ExecuteResult {
    bool success;
    std::string value;
    std::vector<JsErrorMessage> errors;
    std::string runtimeError;
    std::string output;
    double compileMs;
    double runMs;
    double totalMs;
    std::string profile;
};

// 将 Cifa 错误信息转换为 JsErrorMessage（并携带出错行源码文本）
template <typename T>
std::vector<JsErrorMessage> convertErrors(const T& src) {
    std::vector<JsErrorMessage> dst;
    for (const auto& e : src) {
        JsErrorMessage j = {e.filename, e.line, e.col, e.message, ""};
        if (e.has_source_text) {
            j.source = e.source_text;
        }
        dst.push_back(std::move(j));
    }
    return dst;
}

static void appendTranslationError(const CifaBytecode& cifa, std::vector<JsErrorMessage>& errors, const std::string& filename = "<bytecode>") {
    if (errors.empty() && !cifa.get_translation_error().empty()) {
        errors.push_back({filename, 0, 0, cifa.get_translation_error(), ""});
    }
}

static std::string objectToString(const Cifa& cifa, const Object& obj);    // 前向声明（定义在下方）

using Clock = std::chrono::steady_clock;

static double elapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// 编译失败时组装错误结果（execute / executeWithFiles 共用）
static ExecuteResult makeCompileErrorResult(CifaBytecode& cifa, StdoutCapture& capture, double compileMs, const std::string& filename = "<bytecode>") {
    ExecuteResult result;
    result.success = false;
    result.compileMs = compileMs;
    result.runMs = 0.0;
    result.totalMs = compileMs;
    result.output = capture.finish();
    logToConsole(result.output);
    result.errors = convertErrors(cifa.get_errors());
    appendTranslationError(cifa, result.errors, filename);
    return result;
}

// 执行已编译的字节码并组装完整结果（execute / executeWithFiles 共用）
static ExecuteResult finishRun(CifaBytecode& cifa, StdoutCapture& capture, double compileMs, bool enableProfile = false) {
    ExecuteResult result;
    result.success = false;
    result.compileMs = compileMs;

    // 执行编译后的字节码；空入口标签表示从第一个顶层节点开始
    const auto runStart = Clock::now();
    Object obj = cifa.run();
    result.runMs = elapsedMs(runStart);
    result.totalMs = result.compileMs + result.runMs;
    if (enableProfile) result.profile = cifa.get_profile_json();

    result.output = capture.finish();
    // 同时保留浏览器控制台输出（console.log）
    logToConsole(result.output);

    // 新版引擎遇到运行时错误会设置状态并请求退出，返回值不一定再是 Error 对象；
    // has_error() 同时会包含运行时错误，因此必须先检查运行时状态，避免丢失错误文本。
    const bool hostRuntimeError = cifa.Cifa::has_runtime_error();
    if (cifa.has_runtime_error() || hostRuntimeError || obj.getSpecialType() == "Error") {
        auto runtimeErrors = convertErrors(cifa.get_errors());
        if (!runtimeErrors.empty()) {
            result.errors = runtimeErrors;
        }
        std::string runtimeErr = cifa.get_runtime_error();
        if (runtimeErr.empty() && hostRuntimeError) runtimeErr = cifa.Cifa::get_runtime_error();
        if (runtimeErr.empty() && !runtimeErrors.empty()) {
            runtimeErr = runtimeErrors.front().message;
        }
        result.runtimeError = runtimeErr.empty() ? "Runtime error occurred" : runtimeErr;
        return result;
    }

    // 检查其余语法/静态错误
    if (cifa.has_error()) {
        result.errors = convertErrors(cifa.get_errors());
        return result;
    }

    // 成功执行
    result.success = true;
    result.value = objectToString(cifa, obj);
    return result;
}

// 将 Object 转换为字符串（与新版引擎的数值存储和类型名称保持一致）
std::string objectToString(const Cifa& cifa, const Object& obj) {
    if (!obj.hasValue() || obj.getSpecialType() == "NoValue") {
        return "(no return value)";
    }
    if (obj.isType<bool>()) {
        return obj.toBool() ? "true" : "false";
    }
    // int / char 在新版引擎中统一存储为 int64_t，不能先转 double，否则会丢失大整数精度
    if (obj.isType<std::int64_t>()) {
        return std::format("{}", obj.toInt64());
    }
    if (obj.isType<double>()) {
        return std::format("{}", obj.toDouble());
    }
    if (obj.isType<std::string>()) {
        return obj.toString();
    }
    // array、map 及宿主注册类型使用引擎维护的类型名称
    return "<" + cifa.registered_type_name(obj) + ">";
}

// 执行脚本（完整执行，用于运行）
ExecuteResult execute(const std::string& code) {
    ExecuteResult result;
    result.success = false;

    // 重定向 C 层 stdout 以捕获 print/println 输出
    StdoutCapture capture;

    CifaBytecode cifa;

    // 禁用 stderr 输出，通过 API 获取错误
    cifa.set_output_error(false);

    // 使用字节码编译/执行分离 API：先编译为字节码（不执行），编译失败时直接返回语法/静态错误
    const auto compileStart = Clock::now();
    const bool compiled = cifa.compile_script(code);
    const double compileMs = elapsedMs(compileStart);
    if (!compiled) {
        return makeCompileErrorResult(cifa, capture, compileMs);
    }

    // 编译成功后再执行
    return finishRun(cifa, capture, compileMs, false);
}

// 执行脚本并返回运行时性能数据
ExecuteResult executeWithProfile(const std::string& code) {
    StdoutCapture capture;
    CifaBytecode cifa;
    cifa.set_output_error(false);
    // 采样需要在编译前开启：诊断运行会关闭指令融合，使 profile PC 与 CFG 一致。
    cifa.set_profiling_enabled(true);

    const auto compileStart = Clock::now();
    const bool compiled = cifa.compile_script(code);
    const double compileMs = elapsedMs(compileStart);
    if (!compiled) return makeCompileErrorResult(cifa, capture, compileMs);
    return finishRun(cifa, capture, compileMs, true);
}

// 仅语法检查（用于实时 linting）
// 新引擎提供 compile_script：只编译不执行，实时检查更快，且不会触发运行时副作用（如死循环）
std::vector<JsErrorMessage> lint(const std::string& code) {
    CifaBytecode cifa;
    cifa.set_output_error(false);

    cifa.compile_script(code);

    auto errors = convertErrors(cifa.get_errors());
    appendTranslationError(cifa, errors);
    return errors;
}

// 获取内置函数列表（用于自动补全提示）
std::vector<std::string> getBuiltinFunctions() {
    return {
        // 输出 / 字符串 / 类型转换
        "print", "println", "sprintf", "format", "to_string", "to_number", "type", "size",
        "strlen", "strcmp", "strcat", "random", "exit",
        // 数学函数
        "abs", "sqrt", "cbrt", "round", "trunc", "nearbyint", "rint", "ceil", "floor",
        "sin", "cos", "tan", "asin", "acos", "atan", "atan2",
        "sinh", "cosh", "tanh", "exp", "log", "log2", "log10", "pow", "hypot", "fmod",
        "remainder", "erf", "erfc", "tgamma", "lgamma", "copysign", "fdim", "fmax", "fmin",
        "max", "min",
        // 动态执行
        "run_string", "run_file"
    };
}

// 辅助函数：将单个文件写入 Emscripten VFS（用于以编辑器最新内容覆盖入口文件）
static void writeFileToVFS(const std::string& relPath, const std::string& content) {
    const std::string fullPath = "/workspace/" + relPath;
    const size_t lastSlash = fullPath.find_last_of('/');
    if (lastSlash != std::string::npos) {
        const std::string parentDir = fullPath.substr(0, lastSlash);
        const std::string js = "FS.mkdirTree('" + parentDir + "')";
        emscripten_run_script(js.c_str());
    }
    std::ofstream ofs(fullPath);
    if (ofs.is_open()) {
        ofs << content;
        ofs.close();
    }
}

// 辅助函数：清理 VFS 中的 /workspace 目录
static void cleanVFS() {
    // 递归删除 /workspace 目录下的所有文件和子目录
    emscripten_run_script(R"(
        try {
            function cleanDir(path) {
                var entries = FS.readdir(path);
                for (var i = 0; i < entries.length; i++) {
                    var name = entries[i];
                    if (name === '.' || name === '..') continue;
                    var fullPath = path + '/' + name;
                    var stat = FS.stat(fullPath);
                    if (FS.isDir(stat.mode)) {
                        cleanDir(fullPath);
                        FS.rmdir(fullPath);
                    } else {
                        FS.unlink(fullPath);
                    }
                }
            }
            if (FS.analyzePath('/workspace').exists) {
                cleanDir('/workspace');
            }
        } catch(e) { console.warn('VFS cleanup error:', e); }
    )");
}

// 辅助函数：将文件列表写入 Emscripten VFS
static void writeToVFS(const std::vector<std::string>& paths, const std::vector<std::string>& contents) {
    // 先清理旧文件，确保 VFS 与文件树同步
    cleanVFS();

    // 重新创建 /workspace 目录
    emscripten_run_script("FS.mkdirTree('/workspace')");

    for (size_t i = 0; i < paths.size(); ++i) {
        std::string fullPath = std::string("/workspace/") + paths[i];
        // 确保父目录存在
        size_t lastSlash = fullPath.find_last_of('/');
        if (lastSlash != std::string::npos) {
            std::string parentDir = fullPath.substr(0, lastSlash);
            std::string js = std::string("FS.mkdirTree('") + parentDir + "')";
            emscripten_run_script(js.c_str());
        }
        std::ofstream ofs(fullPath);
        if (ofs.is_open()) {
            ofs << contents[i];
            ofs.close();
        }
    }
}

// 将虚拟文件写入 Emscripten VFS，然后执行（支持 #include）
ExecuteResult executeWithFiles(const std::string& code, const std::string& filename,
    const std::vector<std::string>& paths, const std::vector<std::string>& contents) {
    writeToVFS(paths, contents);

    // 用编辑器中当前内容覆盖入口文件（filename 为相对 /workspace 的路径）
    writeFileToVFS(filename, code);

    // 重定向 C 层 stdout
    StdoutCapture capture;

    CifaBytecode cifa;
    cifa.set_output_error(false);

    // 设置 #include 搜索目录为 /workspace
    cifa.set_include_dirs({"/workspace"});

    // 通过 compile_file / run 执行。compile_file 会把入口文件所在目录加入 #include 搜索路径，
    // 因此子目录文件之间的相对 include 也能正确解析
    const auto compileStart = Clock::now();
    const bool compiled = cifa.compile_file("/workspace/" + filename);
    const double compileMs = elapsedMs(compileStart);
    if (!compiled) {
        return makeCompileErrorResult(cifa, capture, compileMs, "workspace/" + filename);
    }
    return finishRun(cifa, capture, compileMs, false);
}

// 多文件执行并返回运行时性能数据
ExecuteResult executeWithFilesWithProfile(const std::string& code, const std::string& filename,
    const std::vector<std::string>& paths, const std::vector<std::string>& contents) {
    writeToVFS(paths, contents);
    writeFileToVFS(filename, code);

    StdoutCapture capture;
    CifaBytecode cifa;
    cifa.set_output_error(false);
    cifa.set_profiling_enabled(true);
    cifa.set_include_dirs({"/workspace"});

    const auto compileStart = Clock::now();
    const bool compiled = cifa.compile_file("/workspace/" + filename);
    const double compileMs = elapsedMs(compileStart);
    if (!compiled) return makeCompileErrorResult(cifa, capture, compileMs, "workspace/" + filename);
    return finishRun(cifa, capture, compileMs, true);
}

// 将虚拟文件写入 Emscripten VFS，然后进行语法检查（支持 #include）
std::vector<JsErrorMessage> lintWithFiles(const std::string& code, const std::string& filename,
    const std::vector<std::string>& paths, const std::vector<std::string>& contents) {
    writeToVFS(paths, contents);
    writeFileToVFS(filename, code);

    CifaBytecode cifa;
    cifa.set_output_error(false);

    // 设置 #include 搜索目录为 /workspace
    cifa.set_include_dirs({"/workspace"});

    // 只编译不执行，纯静态检查（compile_file 会把入口文件所在目录加入 #include 搜索路径）
    cifa.compile_file("/workspace/" + filename);

    auto errors = convertErrors(cifa.get_errors());
    appendTranslationError(cifa, errors, "workspace/" + filename);
    return errors;
}

// 编译为字节码并导出完整 CFG；不执行脚本，不产生运行时副作用。
std::string getProgramCfg(const std::string& code) {
    CifaBytecode cifa;
    cifa.set_output_error(false);
    cifa.compile_script(code);
    return cifa.get_cfg_json();
}

// 多文件版本：先写入 VFS，再编译入口文件并导出 CFG。
std::string getProgramCfgWithFiles(const std::string& code, const std::string& filename,
    const std::vector<std::string>& paths, const std::vector<std::string>& contents) {
    writeToVFS(paths, contents);
    writeFileToVFS(filename, code);

    CifaBytecode cifa;
    cifa.set_output_error(false);
    cifa.set_include_dirs({"/workspace"});
    cifa.compile_file("/workspace/" + filename);
    return cifa.get_cfg_json();
}

EMSCRIPTEN_BINDINGS(cifa_module) {
    // 注册错误信息结构体
    value_object<JsErrorMessage>("JsErrorMessage")
        .field("filename", &JsErrorMessage::filename)
        .field("line", &JsErrorMessage::line)
        .field("col", &JsErrorMessage::col)
        .field("message", &JsErrorMessage::message)
        .field("source", &JsErrorMessage::source);

    // 注册执行结果结构体
    value_object<ExecuteResult>("ExecuteResult")
        .field("success", &ExecuteResult::success)
        .field("value", &ExecuteResult::value)
        .field("errors", &ExecuteResult::errors)
        .field("runtimeError", &ExecuteResult::runtimeError)
        .field("output", &ExecuteResult::output)
        .field("compileMs", &ExecuteResult::compileMs)
        .field("runMs", &ExecuteResult::runMs)
        .field("totalMs", &ExecuteResult::totalMs)
        .field("profile", &ExecuteResult::profile);

    // 注册向量类型
    register_vector<JsErrorMessage>("VectorJsErrorMessage");
    register_vector<std::string>("VectorString");

    // 导出函数
    function("execute", &execute);
    function("executeWithProfile", &executeWithProfile);
    function("lint", &lint);
    function("getBuiltinFunctions", &getBuiltinFunctions);
    function("executeWithFiles", &executeWithFiles);
    function("executeWithFilesWithProfile", &executeWithFilesWithProfile);
    function("lintWithFiles", &lintWithFiles);
    function("getProgramCfg", &getProgramCfg);
    function("getProgramCfgWithFiles", &getProgramCfgWithFiles);
}
