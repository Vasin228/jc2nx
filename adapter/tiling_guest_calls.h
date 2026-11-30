#pragma once

struct PPCContext;

namespace timeshift::renderer {
class TilingHost;
void BeginGuestTiling(PPCContext& context, TilingHost& host);
void EndGuestTiling(PPCContext& context, TilingHost& host);
}  // namespace timeshift::renderer
