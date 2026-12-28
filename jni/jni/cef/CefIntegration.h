#pragma once

#include <cstdint>

namespace SampCefIntegration {
    bool Initialize();
    void Process();
    bool IsInputBlocked();
    void OnGlReset();
    void Shutdown();
    void PreObjectRender(uintptr_t entityPtr);
    void PostObjectRender(uintptr_t entityPtr);
}
