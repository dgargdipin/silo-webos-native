#pragma once

#include <string>

namespace platform {

// Owning surfaceless Mesa EGL context (host experiment only). The context
// must outlive any GlesShellPainter used with it.
class MesaContext {
public:
    bool init(int width, int height);
    std::string renderer() const;
    ~MesaContext();
    MesaContext(const MesaContext&) = delete;
    MesaContext& operator=(const MesaContext&) = delete;
    MesaContext() = default;

private:
    void* display_ = nullptr;
    void* surface_ = nullptr;
    void* context_ = nullptr;
};

} // namespace platform
