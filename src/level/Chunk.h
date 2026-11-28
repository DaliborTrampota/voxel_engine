#pragma once

#include <array>
#include <atomic>
#include <glm/glm.hpp>
#include <iostream>
#include <mutex>


#include "../hash.h"
#include "ChunkID.h"

#include "LayerBuffer.h"
#include "block/Block.h"
#include "block/BlockState.h"
#include "block/Neighbours.h"
#include "block/VariantBlock.h"
#include "block/Vertex.h"
#include "data/IChunkData.h"


#include <LWGL/buffer/Attributes.h>
#include <LWGL/indirect/IndirectTypes.h>

namespace gl {
    class ShaderPipeline;
}

namespace engine {

    class Block;
    class VariantBlock;
    class MultiBlock;

    class World;
    class Engine;
    struct RenderContext;


    class Chunk : public ISerializable {
      public:
        static inline glm::ivec3 Dims{16, 16, 16};

        Chunk(World* world, ChunkID coords, std::unique_ptr<IChunkData> data);
        Chunk(Chunk&) = delete;
        Chunk(Chunk&&) = delete;
        ~Chunk();

        /// @return ID or coordinates of the chunk in the world.
        const ChunkID& id() const { return m_coords; }
        /// @return Position of the chunk in world space.
        glm::ivec3 position() const { return m_coords * m_data->dims; }

        /// @brief Get the dimensions of this chunk type.
        /// @return The dimensions (x, y, z) of the chunk.
        /// @note Override this in derived classes to provide custom chunk dimensions.
        virtual glm::ivec3 dims() const { return m_data->dims; }

        World* world() const { return m_world; }

        template <typename T>
        T* worldAs() const {  // The user knows what world the chunk belongs to, thus static_cast
            return static_cast<T*>(m_world);
        }

        /// @brief Generates the chunk data per TerrainGenerator if not generated yet.
        void populateTerrainData();
        bool generated() const { return m_generated; }
        /// @brief True once the block data is final, possibly before the first mesh build.
        bool populated() const { return m_populated; }

        /// @brief Generates the mesh data for the chunk.
        /// @return true if the mesh was generated, false if it was already generating.
        /// @note This function is thread-safe.
        bool generateMesh();

        /// @brief Marks the mesh stale; inside a World::UrgentEdits scope its remesh jumps the queue.
        void markDirty();

        const Block* getBlock(glm::ivec3 pos, BlockState** state = nullptr);
        void setBlock(const glm::ivec3& pos, BlockID block);
        void setBlock(const glm::ivec3& pos, BlockID block, BlockState state);
        void setBlock(const glm::ivec3& pos, MultiBlock&& multiBlock);


        /// @return ChunkData structure containing all the block/terrain data.
        IChunkData* data() { return m_data.get(); }
        /// @return const ChunkData structure containing all the block/terrain data.
        const IChunkData* data() const { return m_data.get(); }

        using LayerPools = std::array<gl::VertexPool<Vertex>*, Layers::Max>;

        /// @brief Uploads each layer into its pool; layers without a pool keep their mesh until one is registered.
        void uploadVertices(const LayerPools& pools);
        void releaseVertices(const LayerPools& pools);

        glm::mat4 modelMatrix() const;
        const gl::PoolAllocation& alloc(Layer layer) const { return m_renderLayers[layer].allocation; }

        /// @section Events
        // TODO probably remove this
        virtual void afterGenerated() {}


        void serialize(std::ostream& out) const override;
        void deserialize(std::istream& in) override;


      protected:
        World* m_world;
        ChunkID m_coords;
        std::unique_ptr<IChunkData> m_data;
        enum DirtyBits : uint8_t { DirtyBit = 1, UrgentBit = 2 };
        /// @brief One atomic so a build consumes dirty and urgent together.
        std::atomic<uint8_t> m_dirty{0};

        enum class Remesh : uint8_t { None, Normal, Urgent };
        /// @brief Lane of the latest remesh job not yet started, so World::update queues each chunk once.
        std::atomic<Remesh> m_queued{Remesh::None};

        struct GeometryState {
            glm::vec3 axis;
            float angle;
        };

        struct MeshGenContext {
            const Block* block;
            const Geometry* geometry;
            GeometryState geometryState;
            LayerData& storage;
            glm::ivec3 posInChunk;
            glm::ivec3 worldPos;
        };

        GeometryState calculateGeometryState(const Block* block, const BlockState* state) const;
        /// @brief Mesh-build only: the chunk if loaded and populated, else nullptr.
        const Chunk* cachedNeighbour(const ChunkID& id) const;
        /// @brief Mesh-build only: reads through the neighbour cache, InvalidBlockID where a chunk is missing.
        Neighbours getNeighbouringBlocks(glm::ivec3 pos) const;
        void generateMeshForGeometry(const MeshGenContext& ctx);

        void generateMeshForBlock(
            const Block* block,
            glm::ivec3 pos,
            const BlockState* state,
            const glm::ivec3& chunkBlockCoords
        );
        void generateMeshForBlock(
            const VariantBlock* block,
            glm::ivec3 pos,
            const BlockState* state,
            const glm::ivec3& chunkBlockCoords
        );
        void generateMeshForBlock(
            const MultiBlock* block,
            glm::ivec3 pos,
            const BlockState* state,
            const glm::ivec3& chunkBlockCoords
        );

      private:
        std::array<LayerBuffer, Layers::Max> m_renderLayers;

        std::once_flag m_populateOnce;
        std::atomic_bool m_populated{false};
        std::atomic_bool m_generated{false};
        std::atomic_bool m_generatingMesh{false};
        std::atomic_bool m_meshReady{false};
        std::mutex m_backMutex;

        /// @brief 3x3x3 neighbours resolved at most once per mesh build, absent ones included.
        mutable std::array<std::shared_ptr<const Chunk>, 27> m_neighbourCache;
        mutable uint32_t m_neighbourCacheResolved = 0;

        friend class World;
    };


}  // namespace engine
