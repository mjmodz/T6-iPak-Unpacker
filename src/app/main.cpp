#include "formats/greenlight_ipak.hpp"
#include "formats/pc_ipak.hpp"
#include "formats/xbox_ipak.hpp"
#include "names/image_names.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <conio.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace console {

struct Palette {
    const char* reset = "";
    const char* bold = "";
    const char* dim = "";
    const char* cyan = "";
    const char* blue = "";
    const char* magenta = "";
    const char* green = "";
    const char* yellow = "";
    const char* red = "";
    const char* white = "";
};

bool is_output_terminal() {
#ifdef _WIN32
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(fileno(stdout)) != 0;
#endif
}

bool enable_ansi_output() {
#ifdef _WIN32
    const auto handle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (handle == INVALID_HANDLE_VALUE || handle == nullptr)
        return false;
    DWORD mode = 0;
    if (!GetConsoleMode(handle, &mode))
        return false;
    if (!SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        return false;
    SetConsoleTitleW(L"iPak Unpacker");
#endif
    return true;
}

Palette create_palette(const bool color) {
    if (!color)
        return {};
    return {
        "\x1b[0m", "\x1b[1m", "\x1b[90m", "\x1b[96m", "\x1b[94m",
        "\x1b[95m", "\x1b[92m", "\x1b[93m", "\x1b[91m", "\x1b[97m"
    };
}

class ConsoleUi {
public:
    ConsoleUi()
        : interactive_(is_output_terminal()),
          color_enabled_(interactive_ && enable_ansi_output()),
          palette_(create_palette(color_enabled_)) {}

    bool is_interactive() const { return interactive_; }

    void print_banner() const {
        std::cout
            << palette_.cyan << palette_.bold
            << "+======================================================================+\n"
            << "|                    iPak Unpacker  //  Created by MJ                  |\n"
            << "+======================================================================+\n"
            << palette_.reset
            << "   " << palette_.blue << "[ AUTO DETECT ]" << palette_.reset
            << "  ->  " << palette_.magenta << "[ RESTORE NAMES ]" << palette_.reset
            << "  ->  " << palette_.green << "[ EXPORT DDS ]" << palette_.reset << "\n\n";
    }

    void print_startup_help(const fs::path& output_root, const bool include_options) const {
        std::cout
            << palette_.magenta << palette_.bold << "Supported iPaks:" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset << ' '
            << palette_.green << palette_.bold << "Retail PC" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset << ' '
            << palette_.yellow << palette_.bold << "Xenon DLC5" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset << ' '
            << palette_.blue << palette_.bold << "GreenLight Build" << palette_.reset << "\n\n"
            << palette_.magenta << palette_.bold << "How to use iPak_Unpacker.exe:" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset
            << " Simply drag and drop an iPak file onto "
            << palette_.white << palette_.bold << "iPak_Unpacker.exe" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset
            << " You can drag and drop multiple iPak files at once\n\n"
            << palette_.magenta << palette_.bold << "Output:" << palette_.reset << '\n'
            << "  " << palette_.cyan << "-" << palette_.reset << ' '
            << palette_.green << output_root.string() << palette_.reset << '\n';

        if (include_options) {
            std::cout
                << "\n" << palette_.magenta << palette_.bold << "Command-line options:" << palette_.reset << '\n'
                << "  " << palette_.cyan << "--pc" << palette_.reset
                << "            Force the Retail PC parser\n"
                << "  " << palette_.cyan << "--xbox" << palette_.reset
                << "          Force the Xenon DLC5 parser\n"
                << "  " << palette_.cyan << "--greenlight" << palette_.reset
                << "    Force the GreenLight parser\n"
                << "  " << palette_.cyan << "--verify-only" << palette_.reset
                << "   Validate Retail PC images without writing DDS files\n"
                << "  " << palette_.cyan << "--no-overwrite" << palette_.reset
                << "  Do not replace existing output files\n"
                << "  " << palette_.cyan << "--help" << palette_.reset
                << "          Show this help\n";
        }
    }

    void print_status(const std::string& tag, const std::string& message, const char* color) const {
        std::cout << "  " << color << palette_.bold << '[' << std::setw(6) << std::left << tag << ']'
                  << palette_.reset << ' ' << message << '\n' << std::right;
    }

    void clear_line() const {
        if (interactive_)
            std::cout << "\r\x1b[2K" << std::flush;
    }

    const Palette& palette() const { return palette_; }

private:
    bool interactive_ = false;
    bool color_enabled_ = false;
    Palette palette_{};
};

class ActivitySpinner {
public:
    ActivitySpinner(const ConsoleUi& ui, std::string label)
        : ui_(ui), label_(std::move(label)) {}

    void start() {
        if (!ui_.is_interactive()) {
            ui_.print_status("LOAD", label_, ui_.palette().magenta);
            return;
        }

        running_ = true;
        worker_ = std::thread([this] {
            constexpr std::array<char, 4> frames{'|', '/', '-', '\\'};
            std::size_t frame_index = 0;
            while (running_.load()) {
                std::cout << "\r\x1b[2K  " << ui_.palette().cyan << ui_.palette().bold
                          << frames[frame_index % frames.size()] << ui_.palette().reset
                          << "  " << label_ << std::flush;
                ++frame_index;
                std::this_thread::sleep_for(90ms);
            }
        });
    }

    void stop(const bool success, const std::string& message = {}) {
        running_ = false;
        if (worker_.joinable())
            worker_.join();
        ui_.clear_line();
        if (!message.empty())
            ui_.print_status(success ? "READY" : "ERROR", message, success ? ui_.palette().green : ui_.palette().red);
    }

private:
    const ConsoleUi& ui_;
    std::string label_;
    std::atomic<bool> running_{false};
    std::thread worker_;
};

class ExtractionProgressBar {
public:
    explicit ExtractionProgressBar(const ConsoleUi& ui) : ui_(ui) {}

    void render(
        const std::size_t processed,
        const std::size_t total,
        const std::size_t named,
        const std::size_t fallback,
        const std::size_t failed) {

        if (processed == 0) {
            total_ = total;
            ui_.print_status("QUEUE", std::to_string(total_) + " images detected", ui_.palette().cyan);
            ui_.print_status("RUN", "Decoding archive and exporting DDS files", ui_.palette().magenta);
            last_render_ = std::chrono::steady_clock::time_point{};
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        const bool finished = processed >= total;
        if (!finished && last_render_ != std::chrono::steady_clock::time_point{} && now - last_render_ < 35ms)
            return;
        last_render_ = now;

        if (!ui_.is_interactive()) {
            if (finished || processed % 250 == 0) {
                const auto percent = total == 0 ? 100u
                    : static_cast<unsigned>((processed * 100u) / total);
                std::cout << "  Progress: " << percent << "% (" << processed << '/'
                          << total << ")\n";
            }
            return;
        }

        constexpr std::size_t width = 40;
        const double ratio = total == 0
            ? 1.0
            : static_cast<double>(processed) / static_cast<double>(total);
        const auto filled = (std::min)(width, static_cast<std::size_t>(ratio * static_cast<double>(width)));
        const auto percent = static_cast<unsigned>(ratio * 100.0);
        constexpr std::array<char, 4> frames{'|', '/', '-', '\\'};
        const char frame = frames[(processed / 3) % frames.size()];
        const auto& colors = ui_.palette();

        std::cout << "\r\x1b[2K  " << colors.cyan << colors.bold << frame << colors.reset << "  ["
                  << colors.green << std::string(filled, '#')
                  << colors.dim << std::string(width - filled, '.') << colors.reset << "] "
                  << colors.white << colors.bold << std::setw(3) << percent << '%' << colors.reset
                  << "  " << processed << '/' << total
                  << "  " << colors.green << "named:" << named << colors.reset
                  << "  " << colors.yellow << "hash:" << fallback << colors.reset
                  << "  " << (failed == 0 ? colors.dim : colors.red) << "fail:" << failed << colors.reset
                  << std::flush;

        if (finished)
            std::cout << '\n';
    }

private:
    const ConsoleUi& ui_;
    std::size_t total_ = 0;
    std::chrono::steady_clock::time_point last_render_{};
};

}

namespace app {

enum class FormatKind {
    Pc,
    Xbox,
    GreenLight
};

struct AppOptions {
    bool verify_only = false;
    bool overwrite = true;
    std::optional<FormatKind> forced_format;
};

std::uint32_t read_be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24u) |
           (static_cast<std::uint32_t>(p[1]) << 16u) |
           (static_cast<std::uint32_t>(p[2]) << 8u) |
           static_cast<std::uint32_t>(p[3]);
}

std::uint32_t read_le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) |
           (static_cast<std::uint32_t>(p[3]) << 24u);
}

std::string to_utf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

fs::path get_executable_directory() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(1024);
    for (;;) {
        const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0)
            throw std::runtime_error("could not determine the executable directory");
        if (length < buffer.size() - 1)
            return fs::path(std::wstring(buffer.data(), length)).parent_path();
        buffer.resize(buffer.size() * 2);
    }
#elif defined(__linux__)
    std::error_code error;
    const auto executable = fs::read_symlink("/proc/self/exe", error);
    if (!error)
        return executable.parent_path();
    return fs::current_path();
#else
    return fs::current_path();
#endif
}

fs::path locate_name_directory(const fs::path& program_directory) {
    std::vector<fs::path> candidates;
    candidates.push_back(program_directory / "iPak_Utils");

    std::error_code error;
    const auto working_directory = fs::current_path(error);
    if (!error)
        candidates.push_back(working_directory / "iPak_Utils");

    candidates.push_back(program_directory / ".." / "iPak_Utils");
    candidates.push_back(program_directory / ".." / ".." / "iPak_Utils");
    candidates.push_back(program_directory / ".." / ".." / "dist" / "iPak_Utils");

    for (const auto& candidate : candidates) {
        error.clear();
        if (fs::is_directory(candidate, error) && !error) {
            const auto normalized = fs::weakly_canonical(candidate, error);
            return error ? candidate.lexically_normal() : normalized;
        }
    }

    return program_directory / "iPak_Utils";
}

std::string format_label(const FormatKind kind) {
    switch (kind) {
        case FormatKind::Pc: return "Retail PC";
        case FormatKind::Xbox: return "Retail Xbox 360";
        case FormatKind::GreenLight: return "GreenLight";
    }
    return "Unknown";
}

FormatKind detect_archive_format(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        throw std::runtime_error("could not open input file");

    stream.seekg(0, std::ios::end);
    const auto end = stream.tellg();
    if (end < 0)
        throw std::runtime_error("could not determine input size");
    const auto file_size = static_cast<std::uint64_t>(end);
    if (file_size < 16)
        throw std::runtime_error("input file is too small to be a valid IPAK");
    stream.seekg(0, std::ios::beg);

    std::array<std::uint8_t, 16> header{};
    stream.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    if (stream.gcount() != static_cast<std::streamsize>(header.size()))
        throw std::runtime_error("could not read the IPAK header");

    if (header[0] == 'K' && header[1] == 'A' && header[2] == 'P' && header[3] == 'I') {
        const auto version = read_le32(header.data() + 4);
        if (version != 0x00050000u)
            throw std::runtime_error("unsupported retail PC IPAK version");
        return FormatKind::Pc;
    }

    if (!(header[0] == 'I' && header[1] == 'P' && header[2] == 'A' && header[3] == 'K'))
        throw std::runtime_error("invalid IPAK magic");

    const auto version = read_be32(header.data() + 4);
    if (version != 0x00050000u)
        throw std::runtime_error("unsupported Xbox/GreenLight IPAK version");

    const auto section_count = read_be32(header.data() + 12);
    if (section_count == 0 || section_count > 64)
        throw std::runtime_error("invalid IPAK section count");

    const auto table_size = static_cast<std::uint64_t>(section_count) * 16ull;
    if (16ull + table_size > file_size)
        throw std::runtime_error("truncated IPAK section table");

    std::vector<std::uint8_t> table(static_cast<std::size_t>(table_size));
    stream.read(reinterpret_cast<char*>(table.data()), static_cast<std::streamsize>(table.size()));
    if (stream.gcount() != static_cast<std::streamsize>(table.size()))
        throw std::runtime_error("could not read the IPAK section table");

    std::uint32_t metadata_offset = 0;
    std::uint32_t metadata_size = 0;
    for (std::uint32_t i = 0; i < section_count; ++i) {
        const auto* p = table.data() + static_cast<std::size_t>(i) * 16u;
        const auto type = read_be32(p);
        const auto offset = read_be32(p + 4);
        const auto size = read_be32(p + 8);
        if (type == 3u) {
            metadata_offset = offset;
            metadata_size = size;
            break;
        }
    }

    if (metadata_size < 16u || static_cast<std::uint64_t>(metadata_offset) + metadata_size > file_size)
        throw std::runtime_error("IPAK metadata section is missing or invalid");

    stream.seekg(static_cast<std::streamoff>(metadata_offset), std::ios::beg);
    std::array<std::uint8_t, 16> record_header{};
    stream.read(reinterpret_cast<char*>(record_header.data()), static_cast<std::streamsize>(record_header.size()));
    if (stream.gcount() != static_cast<std::streamsize>(record_header.size()))
        throw std::runtime_error("could not read the IPAK metadata section");

    const auto text_size = read_be32(record_header.data() + 8);
    if (text_size == 0 || text_size > metadata_size - 16u)
        throw std::runtime_error("IPAK metadata record is invalid");

    const auto probe_size = (std::min)(static_cast<std::uint32_t>(4096u), text_size);
    std::string probe(static_cast<std::size_t>(probe_size), '\0');
    stream.read(probe.data(), static_cast<std::streamsize>(probe_size));
    if (stream.gcount() != static_cast<std::streamsize>(probe_size))
        throw std::runtime_error("could not read the IPAK metadata text");

    const bool has_iwi = probe.find("iwi: ") != std::string::npos;
    const bool has_offset = probe.find("offset: ") != std::string::npos;
    const bool has_size = probe.find("size: ") != std::string::npos;
    const bool has_format = probe.find("format: ") != std::string::npos;
    const bool has_width = probe.find("width: ") != std::string::npos;
    const bool has_height = probe.find("height: ") != std::string::npos;
    const bool has_levels = probe.find("levels: ") != std::string::npos;
    const bool has_manual = probe.find("manual: ") != std::string::npos;

    if (has_iwi && has_offset && has_size && has_format && has_width && has_height && has_levels && has_manual)
        return FormatKind::Xbox;
    if (has_iwi && has_offset && has_size && !has_format)
        return FormatKind::GreenLight;

    throw std::runtime_error("could not determine whether the archive is retail Xbox or GreenLight");
}

int run_application(const std::vector<fs::path>& arguments) {
    console::ConsoleUi ui;
    ui.print_banner();

    const auto program_directory = get_executable_directory();
    const auto output_root = program_directory / "exported_files";

    AppOptions app_options{};
    std::vector<fs::path> inputs;

    for (const auto& arg_path : arguments) {
        const auto arg = arg_path.string();
        if (arg == "--help" || arg == "-h") {
            ui.print_startup_help(output_root, true);
            return 0;
        }
        if (arg == "--verify-only") {
            app_options.verify_only = true;
            continue;
        }
        if (arg == "--no-overwrite") {
            app_options.overwrite = false;
            continue;
        }
        if (arg == "--pc") {
            if (app_options.forced_format && *app_options.forced_format != FormatKind::Pc) {
                ui.print_status("ERROR", "Only one format override can be used at a time", ui.palette().red);
                return 2;
            }
            app_options.forced_format = FormatKind::Pc;
            continue;
        }
        if (arg == "--xbox") {
            if (app_options.forced_format && *app_options.forced_format != FormatKind::Xbox) {
                ui.print_status("ERROR", "Only one format override can be used at a time", ui.palette().red);
                return 2;
            }
            app_options.forced_format = FormatKind::Xbox;
            continue;
        }
        if (arg == "--greenlight") {
            if (app_options.forced_format && *app_options.forced_format != FormatKind::GreenLight) {
                ui.print_status("ERROR", "Only one format override can be used at a time", ui.palette().red);
                return 2;
            }
            app_options.forced_format = FormatKind::GreenLight;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            ui.print_status("ERROR", "Unknown option: " + arg, ui.palette().red);
            return 2;
        }
        inputs.push_back(arg_path);
    }

    if (inputs.empty()) {
        ui.print_startup_help(output_root, false);
        return 0;
    }

    bool names_loaded = false;
    const auto names_directory = locate_name_directory(program_directory);
    const auto names_directory_utf8 = to_utf8(names_directory);

    std::size_t failed_archives = 0;
    std::size_t successful_images = 0;

    for (std::size_t archive_index = 0; archive_index < inputs.size(); ++archive_index) {
        const auto& input = inputs[archive_index];
        if (archive_index != 0)
            std::cout << '\n';

        ui.print_status("OPEN", input.filename().string(), ui.palette().blue);

        try {
            if (input.extension() != ".ipak" && input.extension() != ".IPAK")
                throw std::runtime_error("input does not have an .ipak extension");

            const auto format = app_options.forced_format.has_value()
                ? *app_options.forced_format
                : detect_archive_format(input);

            ui.print_status(app_options.forced_format ? "FORCE" : "DETECT", format_label(format), ui.palette().cyan);

            if (format == FormatKind::Pc) {
                if (!names_loaded) {
                    std::array<char, 1024> names_error{};
                    console::ActivitySpinner names_spinner(ui, "Initializing image name databases");
                    names_spinner.start();
                    const auto loaded = image_names::load(
                        names_directory_utf8.c_str(), names_error.data(), names_error.size());
                    if (!loaded) {
                        names_spinner.stop(false);
                        ui.print_status("ERROR", "Could not load the image name databases", ui.palette().red);
                        std::cerr << "  Expected folder: " << names_directory.string() << "\n"
                                  << "  Reason: " << names_error.data() << "\n";
                        return 1;
                    }
                    names_spinner.stop(true, "Comparing against " + std::to_string(image_names::count()) + " names in the database");
                    names_loaded = true;
                }

                console::ExtractionProgressBar progress_bar(ui);
                pc_ipak::ExtractionOptions options{};
                options.verify_only = app_options.verify_only;
                options.overwrite = app_options.overwrite;
                options.output_root = output_root;
                options.progress_callback = [&progress_bar](const pc_ipak::ExtractionProgress& progress) {
                    progress_bar.render(progress.processed, progress.total, progress.named, progress.fallback, progress.failed);
                };

                const auto result = pc_ipak::extract_archive(input, options);
                successful_images += result.converted;
                const auto done_color = result.failed == 0 ? ui.palette().green : ui.palette().yellow;
                ui.print_status("DONE", std::to_string(result.converted) + "/" + std::to_string(result.total) +
                           (options.verify_only ? " images verified" : " images exported"), done_color);
                ui.print_status("NAMES", std::to_string(result.named) + " restored | " +
                           std::to_string(result.fallback) + " hash fallback", ui.palette().magenta);
                if (result.failed != 0)
                    ui.print_status("WARN", std::to_string(result.failed) + " failed entries; see manifest.csv", ui.palette().yellow);
                if (!options.verify_only)
                    ui.print_status("OUTPUT", result.output_directory.string(), ui.palette().cyan);
                if (result.failed != 0)
                    ++failed_archives;
                continue;
            }

            if (app_options.verify_only)
                throw std::runtime_error("--verify-only is only supported for retail PC IPAKs");

            if (format == FormatKind::Xbox) {
                console::ExtractionProgressBar progress_bar(ui);
                xbox_ipak::ExtractionOptions options{};
                options.overwrite = app_options.overwrite;
                options.output_root = output_root;
                options.progress_callback = [&progress_bar](const xbox_ipak::ExtractionProgress& progress) {
                    progress_bar.render(progress.processed, progress.total, progress.named, progress.fallback, progress.failed);
                };

                const auto result = xbox_ipak::extract_archive(input, options);
                successful_images += result.converted;
                const auto done_color = result.failed == 0 ? ui.palette().green : ui.palette().yellow;
                ui.print_status("DONE", std::to_string(result.converted) + "/" + std::to_string(result.archive_entries) +
                           " images exported", done_color);
                ui.print_status("NAMES", std::to_string(result.named) + " restored | " +
                           std::to_string(result.fallback) + " hash fallback", ui.palette().magenta);
                if (result.omitted_tail_mips != 0)
                    ui.print_status("NOTE", std::to_string(result.omitted_tail_mips) + " packed tail mip chunk(s) omitted from DDS output", ui.palette().yellow);
                if (result.failed != 0)
                    ui.print_status("WARN", std::to_string(result.failed) + " failed entries; see manifest.csv", ui.palette().yellow);
                ui.print_status("OUTPUT", result.output_directory.string(), ui.palette().cyan);
                if (result.failed != 0)
                    ++failed_archives;
                continue;
            }

            console::ExtractionProgressBar progress_bar(ui);
            greenlight_ipak::ExtractionOptions options{};
            options.overwrite = app_options.overwrite;
            options.output_root = output_root;
            options.progress_callback = [&progress_bar](const greenlight_ipak::ExtractionProgress& progress) {
                progress_bar.render(progress.processed, progress.total, progress.named, progress.fallback, progress.failed);
            };

            const auto result = greenlight_ipak::extract_archive(input, options);
            successful_images += result.converted;
            const auto done_color = result.failed == 0 ? ui.palette().green : ui.palette().yellow;
            ui.print_status("DONE", std::to_string(result.converted) + "/" + std::to_string(result.archive_entries) +
                       " images exported", done_color);
            ui.print_status("NAMES", std::to_string(result.named) + " restored | " +
                       std::to_string(result.fallback) + " hash fallback", ui.palette().magenta);
            if (result.omitted_tail_mips != 0)
                ui.print_status("NOTE", std::to_string(result.omitted_tail_mips) + " packed tail mip chunk(s) omitted from DDS output", ui.palette().yellow);
            if (result.failed != 0)
                ui.print_status("WARN", std::to_string(result.failed) + " failed entries; see manifest.csv", ui.palette().yellow);
            ui.print_status("OUTPUT", result.output_directory.string(), ui.palette().cyan);
            if (result.failed != 0)
                ++failed_archives;
        } catch (const std::exception& ex) {
            ui.clear_line();
            ui.print_status("ERROR", ex.what(), ui.palette().red);
            ++failed_archives;
        }
    }

    if (names_loaded)
        image_names::clear();

    std::cout << '\n';
    const std::string success_text = app_options.verify_only
        ? " images verified successfully"
        : " images unpacked successfully";
    ui.print_status(failed_archives == 0 ? "READY" : "CHECK",
              failed_archives == 0
                  ? std::to_string(successful_images) + success_text
                  : std::to_string(successful_images) + success_text + "; " +
                        std::to_string(failed_archives) + " archive(s) completed with errors",
              failed_archives == 0 ? ui.palette().green : ui.palette().yellow);
    return failed_archives == 0 ? 0 : 1;
}

}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    std::vector<fs::path> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    const auto code = app::run_application(args);
    if (_isatty(_fileno(stdin))) {
        std::cout << "\nPress Any Key to Close..." << std::flush;
        _getch();
    }
    return code;
}
#else
int main(int argc, char** argv) {
    std::vector<fs::path> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    return app::run_application(args);
}
#endif
