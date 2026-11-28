#pragma once

#include "../RenderPass.h"
#include "render/Material.h"
#include "scene/PointLightManager.h"

#include <LWGL/buffer/FBO.h>
#include <LWGL/texture/CubeMapArray.h>

#include <glm/glm.hpp>

namespace engine {

    class PointLightShadowPass : public RenderPass {
      public:
        /// @param maxShadowLights Cube maps allocated, and the shadow budget given to the attached manager.
        PointLightShadowPass(
            glm::ivec2 resolution, const glm::ivec2& shadowRes, uint8_t maxShadowLights
        );

        /// @brief Allocates the cube maps on the first non-null manager; nullptr stops drawing but keeps them.
        void setManager(PointLightManager* pointLightManager);

        void beforeRender(Engine& engine, uint8_t pass) override;
        void afterRender(Engine& engine, uint8_t pass) override;

        uint8_t passes() const override;
        bool shouldRun() const override;

        gl::CubeMapArray& shadowMaps() { return m_shadowMaps; }

      private:
        gl::CubeMapArray m_shadowMaps;
        gl::FBO m_shadowFBO;
        Material m_material;
        PointLightManager* m_pointLightManager = nullptr;
        uint8_t m_maxShadowLights;
        bool m_allocated = false;

        void allocateShadowMaps();
    };
}  // namespace engine