#pragma once

#include <cstdint>
#include <iosfwd>
#include <limits>


// OpenGL Defaults
#define UP glm::vec3{0, 1, 0}
#define NORTH glm::vec3{0, 0, 1}
#define EAST glm::vec3{1, 0, 0}

#define IUP glm::ivec3{0, 1, 0}
#define INORTH glm::ivec3{0, 0, 1}
#define IEAST glm::ivec3{1, 0, 0}


namespace engine {
    using TexID = unsigned int;
    using BlockID = uint32_t;
    using Layer = uint8_t;
    enum class LayerOcclusion {
        Occludes,
        SeeThrough
    };

    struct ChunkID;

    constexpr BlockID InvalidBlockID = std::numeric_limits<BlockID>::max();

    // Render layer constants
    namespace Layers {
        constexpr Layer Any = 0;
        constexpr Layer Opaque = 1;
        constexpr Layer Transparent = 2;
        /// @brief First layer id a game may register with World::registerRenderLayer.
        constexpr Layer FirstCustom = 3;
        constexpr Layer Max = 8;
    }  // namespace Layers

    namespace UniformBindings {
        constexpr uint16_t LightSpaceMatrices = 0;
        /// @brief First binding index a game may use for custom uniforms.
        constexpr uint16_t FirstCustom = 4;
    }  // namespace UniformBindings


}  // namespace engine

std::ostream& operator<<(std::ostream& os, const engine::ChunkID& chID);