// Host-only golden driver: writes the Home layout rects and three shell
// frames (initial, Right+60ms, Right+settled) for check_shell_goldens.py.
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "home_layout_fixture.hpp"
#include "platform/frame_png.hpp"
#include "platform/shell_runtime.hpp"
#ifdef SILO_HAVE_MESA
#include "platform/gles_shell.hpp"
#include "platform/mesa_context.hpp"
#endif
#include "platform/software_frame.hpp"
#include "ui/layout.hpp"
#include "ui/shell_paint.hpp"

namespace {

using namespace std::chrono_literals;

bool writeBytes(const std::filesystem::path& path, const std::string& png) {
    std::ofstream out(path, std::ios::binary);
    out.write(png.data(), (std::streamsize)png.size());
    return out.good() && !png.empty();
}

bool writePng(const std::filesystem::path& path, const ui::Shell& shell, ui::FrameTime now) {
    const std::vector<ui::PaintRect> paint =
        ui::buildShellPaint(shell, now, ui::Rgb{0x12, 0x34, 0x56});
    return writeBytes(path, platform::encodeFramePng(platform::rasterizeShell(1920, 1080, paint), 1920, 1080));
}

#ifdef SILO_HAVE_MESA
bool writePngMesa(const std::filesystem::path& path, const ui::Shell& shell, ui::FrameTime now,
                  platform::GlesShellPainter& painter) {
    const std::vector<ui::PaintRect> paint =
        ui::buildShellPaint(shell, now, ui::Rgb{0x12, 0x34, 0x56});
    painter.draw(1920, 1080, paint);
    std::string png;
    return platform::readGlesFramePng(1920, 1080, png) && writeBytes(path, png);
}
#endif

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path outDir;
    bool mesa = false;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--out") outDir = argv[i + 1];
        if (std::string(argv[i]) == "--backend" && std::string(argv[i + 1]) == "mesa") mesa = true;
    }
    if (outDir.empty()) {
        std::cerr << "usage: silo_shell_golden --out DIR\n";
        return 2;
    }
    std::filesystem::create_directories(outDir);

    // Home layout golden (same fixture as the layout unit tests).
    ui::Element home = m2test::makeHomeLayoutFixture();
    ui::solveLayout(home, ui::LayoutConstraints{1920, 1080});
    nlohmann::json rects = nlohmann::json::array();
    ui::visitPreorder(home, [&](const ui::Element& e, const ui::Element*) {
        rects.push_back({{"id", e.id},
                         {"rect", {{"x", e.rect.x}, {"y", e.rect.y}, {"w", e.rect.w}, {"h", e.rect.h}}},
                         {"visible", e.visible}});
    });
    std::ofstream(outDir / "home.rects.json") << rects.dump(2) << "\n";

    // Frame goldens with an explicit clock (no wall time).
    platform::ShellRuntime runtime{ui::FrameTime{}};
    bool ok = true;
    if (mesa) {
#ifdef SILO_HAVE_MESA
        platform::MesaContext context;
        platform::GlesShellPainter painter;
        if (!context.init(1920, 1080) || !painter.init()) {
            std::cerr << "mesa backend unavailable\n";
            return 1;
        }
        std::cout << "renderer=" << context.renderer() << "\n";
        ok = writePngMesa(outDir / "shell-initial.png", runtime.shell(), ui::FrameTime{}, painter);
        runtime.enqueue(ui::RemoteKey::Right);
        runtime.step(ui::FrameTime{});
        ok = writePngMesa(outDir / "shell-right-60ms.png", runtime.shell(), ui::FrameTime{} + 60ms, painter) && ok;
        ok = writePngMesa(outDir / "shell-right-settled.png", runtime.shell(), ui::FrameTime{} + 120ms, painter) && ok;
#else
        std::cerr << "mesa backend not compiled (SILO_M2_MESA=OFF)\n";
        return 1;
#endif
    } else {
        ok = writePng(outDir / "shell-initial.png", runtime.shell(), ui::FrameTime{});
        runtime.enqueue(ui::RemoteKey::Right);
        runtime.step(ui::FrameTime{});
        ok = writePng(outDir / "shell-right-60ms.png", runtime.shell(), ui::FrameTime{} + 60ms) && ok;
        ok = writePng(outDir / "shell-right-settled.png", runtime.shell(), ui::FrameTime{} + 120ms) && ok;
    }
    if (!ok) {
        std::cerr << "golden driver: frame write failed\n";
        return 1;
    }
    std::cout << "wrote goldens to " << outDir << "\n";
    return 0;
}
