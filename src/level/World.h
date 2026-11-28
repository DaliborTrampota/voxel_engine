#pragma once

#include <future>
#include <glm/glm.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "events/LevelEventSource.h"

#include "Chunk.h"
#include "ITerrainGenerator.h"
#include "block/Vertex.h"
#include "render/Material.h"
#include "render/RenderPass.h"
#include "render/Renderable.h"
#include "scene/AmbientLight.h"
#include "scene/DirectionalLight.h"
#include "scene/PointLightManager.h"
#include "scene/Skybox.h"
#include "scene/Updateable.h"
#include "utility/ThreadPool.h"


#include <LWGL/indirect/IndirectBuffer.h>
#include <LWGL/indirect/VertexPool.h>

namespace gl {
    class ShaderPipeline;
    class TextureArray;
    class CubeMapArray;
}  // namespace gl

namespace engine {
    class Chunk;
    class Engine;
    struct ChunkID;
    struct RenderContext;

    class World : public Renderable,
                  public Updateable,
                  public LevelEventSource {
      public:
        World(std::unique_ptr<ITerrainGenerator> gen, uint32_t genThreads = 8);
        World(std::unique_ptr<ITerrainGenerator> gen, glm::ivec3 chunkDims, uint32_t genThreads = 8);
        ~World();

        /// @brief While alive, chunks this thread marks dirty are remeshed ahead of other queued work.
        class UrgentEdits {
          public:
            UrgentEdits() { ++t_depth; }
            ~UrgentEdits() { --t_depth; }
            UrgentEdits(const UrgentEdits&) = delete;
            UrgentEdits& operator=(const UrgentEdits&) = delete;

            static bool active() { return t_depth > 0; }

          private:
            inline static thread_local int t_depth = 0;
        };

        /// @brief Get the chunk dimensions for this world.
        /// @return The dimensions of chunks in this world.
        glm::ivec3 chunkDims() const { return m_chunkDims; }

        /// @section Chunk management

        /// @brief Loads chunks in the given range.
        /// @param unloadRest If true, all chunks outside the range will be unloaded.
        /// @return A shared_future that becomes ready when all chunks are loaded and generated
        virtual std::future<void> loadChunks(
            const glm::ivec3& from, const glm::ivec3& to, bool unloadRest = false
        );

        /// @brief Unloads chunks in the given range.
        /// @note This function fires a ChunkUnloadEvent for each chunk that is unloaded.
        virtual void unloadChunks(const glm::ivec3& from, const glm::ivec3& to);

        /// @brief Unloads all chunks except the given ones.
        /// @param except Chunks to keep loaded.
        /// @note This function fires a ChunkUnloadEvent for each chunk that is unloaded.
        void unloadAllChunks(const std::vector<ChunkID>& except = {});

        /// @brief Unloads given chunks from memory.
        /// @param ids Chunks to unload.
        /// @note This function does not fire any events.
        void unloadChunksFromMemory(const std::vector<ChunkID>& ids);

        std::shared_ptr<Chunk> getChunk(const ChunkID& id);
        std::shared_ptr<const Chunk> getChunk(const ChunkID& id) const;

        /// @brief Gets a chunk and casts it to the specified custom chunk type.
        /// @tparam T The custom chunk type (must inherit from Chunk).
        /// @param id The chunk ID to retrieve.
        /// @return A shared_ptr to the chunk cast to type T.
        /// @note This is a convenience method that performs a static_pointer_cast internally.
        ///       If the chunk doesn't exist, returns nullptr.
        /// @example auto customChunk = world->getChunkAs<MyCustomChunk>(chunkID);
        template <typename T>
        std::shared_ptr<T> getChunkAs(const ChunkID& id);

        /// @brief Gets a const chunk and casts it to the specified custom chunk type.
        /// @tparam T The custom chunk type (must inherit from Chunk).
        /// @param id The chunk ID to retrieve.
        /// @return A shared_ptr to the const chunk cast to type T.
        /// @note This is a convenience method that performs a static_pointer_cast internally.
        ///       If the chunk doesn't exist, returns nullptr.
        template <typename T>
        std::shared_ptr<const T> getChunkAs(const ChunkID& id) const;

        /// @brief A copy of the loaded chunk ids, taken under the world lock; safe while generation runs.
        std::vector<ChunkID> loadedChunks() const;

        /// @brief Checks if the surrounding chunks need to be updated due to a block change.
        /// @param chID The chunk that was changed.
        /// @param pos The position of the block that was changed.
        void checkAndUpdateSurroundingChunks(const ChunkID& chID, const glm::ivec3& pos);

        /// @section Block management

        /// @brief Gets the block ID at the given position.
        /// @param chID The chunk to query the block from
        /// @param pos The position of the block within the chunk (0 to Chunk::Dims)
        /// @param fallbackToGenerator If true, the generator will be used to get the block ID if the chunk is missing or not yet populated
        /// @param state [out] The state of the block. If nullptr, the state will not be returned.
        /// @return the block ID or engine::InvalidBlockID if:
        ///         - The position is out of bounds (eg less than or greater than Chunk::Dims)
        ///         - The chunk is missing or not yet populated and fallbackToGenerator is false
        BlockID getBlockID(
            const ChunkID& chID,
            const glm::ivec3& pos,
            bool fallbackToGenerator,
            BlockState** state = nullptr
        );

        void setBlock(
            const ChunkID& chID,
            const glm::ivec3& pos,
            BlockID blockID,
            std::optional<BlockState> state = std::nullopt
        );
        void setBlock(const ChunkID& chID, const glm::ivec3& pos, MultiBlock&& multiBlock);
        MultiBlock* getMultiBlock(const ChunkID& chID, const glm::ivec3& pos);


        void setBlock(
            glm::ivec3 pos, BlockID blockID, std::optional<BlockState> state = std::nullopt
        );
        void setBlock(glm::ivec3 pos, MultiBlock&& multiBlock);
        MultiBlock* getMultiBlock(glm::ivec3 pos);

        /// @brief Gets the block ID at the given position.
        /// @param pos The position of the block in world space
        /// @param fallbackToGenerator If true, the generator will be used to get the block ID if the chunk is missing or not yet populated
        /// @param state [out] The state of the block. If nullptr, the state will not be returned.
        /// @return the block ID or engine::InvalidBlockID if:
        ///         - The chunk is missing or not yet populated and fallbackToGenerator is false
        BlockID getBlockID(glm::vec3 pos, bool fallbackToGenerator, BlockState** state = nullptr);

        /// @brief Gets the terrain generator for this world.
        /// @return Pointer to the terrain generator.
        const ITerrainGenerator* getGenerator() const { return m_generator.get(); }
        const Material& getMaterial() const { return m_material; }
        Skybox& getSkybox() { return m_skybox; }
        AmbientLight& getAmbientLight() { return m_ambientLight; }

        void setAmbientLight(const AmbientLight& ambientLight);
        void setOmniShadowMaps(gl::CubeMapArray& omniShadowMaps);
        void setDirectionalShadowMaps(gl::TextureArray& directionalShadowMaps);

        void setDirectionalLight(DirectionalLight&& directionalLight);
        DirectionalLight& getDirectionalLight() { return m_directionalLight; }
        PointLightManager& getPointLightManager() { return m_pointLightManager; }

        /// @brief Gives blocks of `layer` their own vertex pool, drawn each frame by the passes in `passMask`.
        /// Call on the render thread; Opaque and Transparent are registered by the constructor.
        /// @note Must be called before any chunks are created.
        void registerRenderLayer(
            Layer layer,
            RenderPass::ID passMask,
            LayerOcclusion occlusion,
            uint32_t capacity = m_poolCapacity
        );

        virtual void render(Engine& engine, const Camera* camera, int pass = 0) override;
        virtual void update(float dt) override;


        /// @section Events


        virtual void afterBlockSet(
            const glm::ivec3& pos, BlockID blockID, const BlockState* state = nullptr
        ) {}
        // virtual void multiBlockUpdated(const glm::ivec3& pos, MultiBlock* block) {};

      protected:
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> m_chunks;
        std::unordered_set<ChunkID> m_loadedChunks;
        std::unique_ptr<ITerrainGenerator> m_generator = nullptr;
        glm::ivec3 m_chunkDims;

        // TODO size dynamically? based on ViewDistance?
        static constexpr uint32_t m_poolCapacity = 4'000'000;
        struct RenderLayer {
            std::unique_ptr<gl::VertexPool<Vertex>> pool;
            std::unique_ptr<gl::IndirectBuffer> batch;
            /// @brief Chunks within a shadow-casting point light's radius; only for layers with PointLightShadow.
            std::unique_ptr<gl::IndirectBuffer> lightBatch;
            RenderPass::ID passMask = 0;
            LayerOcclusion occlusion = LayerOcclusion::SeeThrough;
        };
        std::array<RenderLayer, Layers::Max> m_renderLayers;
        Chunk::LayerPools m_layerPools{};


        Material m_material;
        Skybox m_skybox;
        AmbientLight m_ambientLight;
        DirectionalLight m_directionalLight;
        PointLightManager m_pointLightManager;

        ThreadPool m_genPool;

        /// @brief Factory method for creating chunks. Override this to provide custom Chunk subclasses.
        /// @param id The chunk coordinates to create the chunk at.
        /// @return A shared pointer to the newly created chunk.
        /// @note The default implementation creates a standard Chunk.
        ///       Custom World subclasses can override this to return custom Chunk types.
        virtual std::shared_ptr<Chunk> createChunk(const ChunkID& id);

        /// @brief Checks if the face of current block facing given direction can be seen and thus should be rendered.
        /// @param curBlock The current block.
        /// @param neighbourChunk The chunk containing the neighbouring block, or nullptr if not loaded.
        /// @param neighbourPos The neighbouring block's position local to neighbourChunk.
        /// @return true if the face can be seen (face should be rendered), false otherwise.
        bool canSeeFace(
            const Block& curBlock, const Chunk* neighbourChunk, const glm::ivec3& neighbourPos
        ) const;


        friend class Chunk;

      private:
        void updateChunk(ChunkID id, bool urgent);
        /// @brief Fires the before-load event and populates the chunk, once, whichever job gets there first.
        void ensurePopulated(const std::shared_ptr<Chunk>& chunk);
        mutable std::shared_mutex m_mutex;
    };

    template <typename T>
    std::shared_ptr<T> World::getChunkAs(const ChunkID& id) {
        static_assert(std::is_base_of<Chunk, T>::value, "T must inherit from Chunk");
        auto chunk = getChunk(id);
        return std::static_pointer_cast<T>(chunk);
    }

    template <typename T>
    std::shared_ptr<const T> World::getChunkAs(const ChunkID& id) const {
        static_assert(std::is_base_of<Chunk, T>::value, "T must inherit from Chunk");
        auto chunk = getChunk(id);
        return std::static_pointer_cast<const T>(chunk);
    }

}  // namespace engine