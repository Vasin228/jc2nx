#pragma once

#include <cstdint>
#include <span>

namespace timeshift::renderer {

bool ResourceHooksEnabled();
void SetCoordinatedBackendActive(bool active);
void AfterVertexRegistration(uint32_t shader, uint32_t physical);
void AfterPixelRegistration(uint32_t shader, uint32_t physical);
void AfterDeclarationCreation(uint32_t declaration, uint32_t elements);
void BeforeResourceDestroy(uint32_t resource);

}  // namespace timeshift::renderer

namespace renut::gpu {
void RegisterCopiedGuestShader(uint32_t shader, std::span<const uint8_t> container, bool pixel);
void RegisterCopiedGuestDeclaration(uint32_t declaration, std::span<const uint8_t> elements);
}  // namespace renut::gpu
