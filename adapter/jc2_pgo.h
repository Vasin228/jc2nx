#pragma once

namespace jc2::pgo {

#if !defined(__SWITCH__)
inline void Start() {}
inline void DumpNow() {}
inline void Stop() {}
#else
void Start();
void DumpNow();
void Stop();
#endif

}  // namespace jc2::pgo
