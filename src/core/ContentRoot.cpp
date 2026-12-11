#include "core/ContentRoot.h"
#include "core/TextUtil.h"

namespace mmdx {

namespace {
std::filesystem::path& Override() {
    static std::filesystem::path dir;
    return dir;
}
} // namespace

std::filesystem::path ContentDir() {
    const std::filesystem::path& o = Override();
    return o.empty() ? ExecutableDir() : o;
}

void SetContentDirOverride(const std::filesystem::path& dir) { Override() = dir; }

} // namespace mmdx
