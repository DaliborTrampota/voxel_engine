#include "World.h"

#include <LWGL/texture/CubeMapArray.h>

#include "../Globals.h"
#include "ITerrainGenerator.h"
#include "block/Block.h"
#include "data/RegistryManager.h"
#include "data/TextureManager.h"
#include "events/LevelEvents.h"
#include "level/Chunk.h"
#include "level/data/DenseGrid.h"
#include "physics/Shapes.h"
#include "render/Engine.h"
#include "render/RenderContext.h"
#include "scene/Camera.h"
#include "utility/CoordUtils.h"


#include <algorithm>
#include <memory>

#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/component_wise.hpp>
#include <glm/gtx/norm.hpp>

// TODO dont set chunk dirty from world, use chunk methods to set blocks

using namespace engine;

namespace {
    RegistryManager::BlockRegistryT& blocks = RegistryManager::Blocks();
}

World::World(std::unique_ptr<ITerrainGenerator> gen, uint32_t genThreads)
    : World(std::move(gen), Chunk::Dims, genThreads) {}

World::World(std::unique_ptr<ITerrainGenerator> gen, glm::ivec3 chunkDims, uint32_t genThreads)
    : m_generator(std::move(gen)),
      m_chunkDims(chunkDims),
      m_genPool(genThreads),
      m_material(
          "resources/shaders/ChunkVert.glsl", "resources/shaders/ChunkFrag.glsl", "ChunkMaterial"
      ) {
    m_material.use();
    m_material.setShadowSupport(true);
    m_material.setTexture(0, TextureManager::Get().blockTextures(), "blockTextures");
    registerRenderLayer(
        Layers::Opaque,
        RenderPass::Scene | RenderPass::DirectionalShadow | RenderPass::PointLightShadow,
        LayerOcclusion::Occludes
    );
    registerRenderLayer(
        Layers::Transparent,
        RenderPass::SceneTransparent | RenderPass::DirectionalShadow,
        LayerOcclusion::SeeThrough
    );
    printf("World created\n");

    m_generator->setWorld(this);
}

void World::registerRenderLayer(
    Layer layer, RenderPass::ID passMask, LayerOcclusion occlusion, uint32_t capacity
) {
    assert(
        layer < Layers::Max && !m_renderLayers[layer].pool &&
        "layer out of range or already registered"
    );
    assert(m_chunks.empty() && "registerRenderLayer must be called before any chunks are created");


    RenderLayer& renderLayer = m_renderLayers[layer];
    renderLayer.pool = std::make_unique<gl::VertexPool<Vertex>>(capacity);
    renderLayer.batch = std::make_unique<gl::IndirectBuffer>();
    if (passMask & RenderPass::PointLightShadow)
        renderLayer.lightBatch = std::make_unique<gl::IndirectBuffer>();
    renderLayer.passMask = passMask;
    renderLayer.occlusion = occlusion;
    m_layerPools[layer] = renderLayer.pool.get();
}

World::~World() {
    printf("World deleted\n");
    m_genPool.stop();
}

std::future<void> World::loadChunks(const glm::ivec3& from, const glm::ivec3& to, bool unloadRest) {
    m_genPool.pause();

    std::vector<std::shared_ptr<const Chunk>> unloadEvents;
    std::vector<Job> jobs;
    std::unordered_set<ChunkID> created;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (unloadRest) {
            for (auto it = m_loadedChunks.begin(); it != m_loadedChunks.end();) {
                const ChunkID& id = *it;
                if (id.x < from.x || id.x > to.x || id.y < from.y || id.y > to.y || id.z < from.z ||
                    id.z > to.z) {
                    auto chunkIt = m_chunks.find(id);
                    if (chunkIt != m_chunks.end()) {
                        unloadEvents.push_back(chunkIt->second);
                    }

                    it = m_loadedChunks.erase(it);
                } else {
                    ++it;
                }
            }
        }

        for (int x = from.x; x <= to.x; ++x) {
            for (int y = from.y; y <= to.y; ++y) {
                for (int z = from.z; z <= to.z; ++z) {
                    ChunkID id = ChunkID(x, y, z);
                    auto it = m_chunks.find(id);
                    if (it != m_chunks.end()) {
                        m_loadedChunks.insert(id);
                        continue;
                    }

                    auto chunk = createChunk(id);
                    m_chunks.emplace(id, chunk);
                    created.insert(id);

                    // Neighbours from earlier loads may have meshed without this chunk.
                    std::vector<ChunkID> preexisting;
                    for (Side side : IterateSides) {
                        const ChunkID nid(id + sideDirection(side));
                        if (m_chunks.contains(nid) && !created.contains(nid))
                            preexisting.push_back(nid);
                    }

                    jobs.push_back([this, id, chunk, preexisting = std::move(preexisting)] {
                        ensurePopulated(chunk);
                        for (Side side : IterateSides)
                            if (auto neighbour = getChunk(ChunkID(id + sideDirection(side))))
                                ensurePopulated(neighbour);
                        chunk->generateMesh();

                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_chunks.find(id) != m_chunks.end()) {
                            m_loadedChunks.insert(id);
                        }
                        for (const ChunkID& nid : preexisting) {
                            auto it = m_chunks.find(nid);
                            if (it != m_chunks.end())
                                it->second->markDirty();
                        }
                    });
                }
            }
        }
    }

    if (!unloadEvents.empty()) {
        m_genPool.add([this, unloadEvents = std::move(unloadEvents)] {
            for (auto& chunk : unloadEvents) {
                ChunkUnloadEvent event(chunk);
                fireChunkUnloadEvent(&event);
            }
        });
    }

    m_genPool.resume();
    return m_genPool.addBatch(jobs);
}

void World::ensurePopulated(const std::shared_ptr<Chunk>& chunk) {
    std::call_once(chunk->m_populateOnce, [&] {
        ChunkBeforeLoadEvent event(chunk);
        fireChunkBeforeLoadEvent(&event);
        chunk->populateTerrainData();
        chunk->m_populated = true;
    });
}

void World::unloadChunks(const glm::ivec3& from, const glm::ivec3& to) {
    std::vector<std::shared_ptr<const Chunk>> unloadEvents;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int x = from.x; x <= to.x; ++x) {
            for (int y = from.y; y <= to.y; ++y) {
                for (int z = from.z; z <= to.z; ++z) {
                    ChunkID coord = ChunkID(x, y, z);
                    auto it = m_loadedChunks.find(coord);
                    if (it != m_loadedChunks.end()) {
                        m_loadedChunks.erase(it);

                        auto chunkIt = m_chunks.find(coord);
                        if (chunkIt != m_chunks.end()) {
                            unloadEvents.push_back(chunkIt->second);
                        }
                    }
                }
            }
        }
    }

    if (!unloadEvents.empty()) {
        m_genPool.add([this, unloadEvents = std::move(unloadEvents)] {
            for (auto& chunk : unloadEvents) {
                ChunkUnloadEvent event(chunk);
                fireChunkUnloadEvent(&event);
            }
        });
    }
}

void World::unloadAllChunks(const std::vector<ChunkID>& except) {
    std::vector<std::shared_ptr<const Chunk>> unloadEvents;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (except.empty()) {
            for (auto& id : m_loadedChunks) {
                auto it = m_chunks.find(id);
                if (it != m_chunks.end()) {
                    unloadEvents.push_back(it->second);
                }
            }
            m_loadedChunks.clear();
        } else {
            for (auto it = m_loadedChunks.begin(); it != m_loadedChunks.end();) {
                if (std::find(except.begin(), except.end(), *it) == except.end()) {
                    auto chunkIt = m_chunks.find(*it);
                    if (chunkIt != m_chunks.end()) {
                        unloadEvents.push_back(chunkIt->second);
                    }
                    it = m_loadedChunks.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    // Fire events asynchronously AFTER releasing the lock - prevents blocking
    if (!unloadEvents.empty()) {
        m_genPool.add([this, unloadEvents = std::move(unloadEvents)] {
            for (auto& chunk : unloadEvents) {
                ChunkUnloadEvent event(chunk);
                fireChunkUnloadEvent(&event);
            }
        });
    }
}

std::vector<ChunkID> World::loadedChunks() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return {m_loadedChunks.begin(), m_loadedChunks.end()};
}

void World::unloadChunksFromMemory(const std::vector<ChunkID>& ids) {
    m_genPool.pause();
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const ChunkID& id : ids) {
        auto it = m_chunks.find(id);
        if (it != m_chunks.end()) {
            it->second->releaseVertices(m_layerPools);
            m_chunks.erase(it);
        }
    }
    m_genPool.resume();
}

std::shared_ptr<Chunk> World::getChunk(const ChunkID& id) {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto it = m_chunks.find(id);
    if (it == m_chunks.end()) {
        return nullptr;
    }
    return it->second;
}

std::shared_ptr<const Chunk> World::getChunk(const ChunkID& id) const {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto it = m_chunks.find(id);
    if (it == m_chunks.end()) {
        return nullptr;
    }
    return it->second;
}

BlockID World::getBlockID(
    const ChunkID& chID, const glm::ivec3& pos, bool fallbackToGenerator, BlockState** state
) {
    auto chunk = m_chunks.find(chID);
    if (chunk == m_chunks.end() || !chunk->second->populated()) {
        if (fallbackToGenerator)
            return m_generator->voxelAt(pos + chID * m_chunkDims);
        return InvalidBlockID;
    }
    if (state) {
        return chunk->second->m_data->getBlockAndState(pos, *state);
    }
    return chunk->second->m_data->getBlock(pos);
}

BlockID World::getBlockID(glm::vec3 pos, bool fallbackToGenerator, BlockState** state) {
    ChunkID chID = extractChunkCoords(pos, m_chunkDims);
    auto chunk = m_chunks.find(chID);
    if (chunk == m_chunks.end() || !chunk->second->populated()) {
        if (fallbackToGenerator)
            return m_generator->voxelAt(glm::ivec3(pos) + chID * m_chunkDims);
        return InvalidBlockID;
    }
    if (state) {
        return chunk->second->m_data->getBlockAndState(pos, *state);
    }
    return chunk->second->m_data->getBlock(pos);
}

bool World::canSeeFace(
    const Block& curBlock, const Chunk* neighbourChunk, const glm::ivec3& neighbourPos
) const {
    if (!neighbourChunk)  // Chunk not generated
        return false;

    const Block* block =
        RegistryManager::Blocks().get(neighbourChunk->m_data->getBlock(neighbourPos));
    if (block->getID() == 0)
        return true;

    // ) || (curBlock.isVoxel() && !block.isVoxel())
    if (!curBlock.isVoxel() && block->isVoxel()) {
        return true;
        // TODO figure out, either ignore and always draw face or its gonna be pain and check if faces are on same plane and if one contains the other and draw only the bigger
        // dir = -dir;  // Reverse dir to find face facing the current block
        // for (const auto& f : block.geometry()->faces()) {
        //     if (f.cullDir == dir)  // todo check if the faces are on the same plane
        //         return true;
        // }
        // return false;
    } else if (curBlock.isVoxel() && block->isVoxel()) {
        // TODO is it worth figuring out which faces should not be rendered?
        return true;
    }

    bool sameBlock = block->getID() == curBlock.getID();
    if (sameBlock)
        return false;

    if (curBlock.layer() == Layers::Any)
        return block->isSolid() && curBlock.isSolid();

    return m_renderLayers[block->layer()].occlusion == LayerOcclusion::SeeThrough;
}

void World::render(Engine& engine, const Camera* camera, int pass) {
    m_pointLightManager.update(camera);


    m_material.setVec2("resolution", engine.window()->windowSize());
    m_material.setFloat("nearPlane", camera->nearPlane());
    m_material.setFloat("farPlane", camera->farPlane());

    // Copy chunk pointers while holding lock, then render without lock
    std::vector<std::shared_ptr<Chunk>> chunksToRender;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        chunksToRender.reserve(m_loadedChunks.size());
        for (const ChunkID& pos : m_loadedChunks) {
            auto it = m_chunks.find(pos);
            if (it != m_chunks.end()) {
                chunksToRender.push_back(it->second);
            }
        }
    }

    std::array<Plane, 6> frustum = camera->getFrustum();

    for (RenderLayer& layer : m_renderLayers) {
        if (layer.batch)
            layer.batch->begin();
        if (layer.lightBatch)
            layer.lightBatch->begin();
    }
    for (const auto& chunk : chunksToRender) {
        AABB chunkAABB{
            .min = glm::vec3(chunk->id() * m_chunkDims),
            .max = glm::vec3((chunk->id() + 1) * m_chunkDims)
        };
        bool inLight = false;
        for (uint32_t i = 0; i < m_pointLightManager.shadowLightCount() && !inLight; i++) {
            const PointLight& light = m_pointLightManager.lights()[i];
            inLight = chunkAABB.intersects(Sphere(light.position, light.radius));
        }
        if (!inLight)
            continue;

        glm::mat4 model = chunk->modelMatrix();
        for (size_t layer = 0; layer < m_renderLayers.size(); ++layer) {
            const gl::PoolAllocation& alloc = chunk->alloc(static_cast<Layer>(layer));
            if (m_renderLayers[layer].lightBatch && alloc.isValid())
                m_renderLayers[layer].lightBatch->add(alloc, model);
        }
    }

    // Render without lock - shared_ptr keeps chunks alive
    for (auto& chunk : chunksToRender) {
        AABB chunkAABB{
            .min = glm::vec3(chunk->id() * m_chunkDims),
            .max = glm::vec3((chunk->id() + 1) * m_chunkDims)
        };
        bool visible = true;
        for (const auto& plane : frustum) {
            if (chunkAABB.isOutsidePlane(plane)) {
                visible = false;
                break;
            }
        }
        if (visible) {
            chunk->uploadVertices(m_layerPools);

            glm::mat4 model = chunk->modelMatrix();
            for (size_t layer = 0; layer < m_renderLayers.size(); ++layer) {
                const gl::PoolAllocation& alloc = chunk->alloc(static_cast<Layer>(layer));
                if (m_renderLayers[layer].batch && alloc.isValid())
                    m_renderLayers[layer].batch->add(alloc, model);
            }
        }
    }

    for (RenderLayer& layer : m_renderLayers) {
        if (!layer.batch)
            continue;
        layer.batch->upload();
        engine.submitRender(
            IndirectRenderContext{
                .pool = layer.pool.get(),
                .batch = layer.batch.get(),
                .material = &m_material,
                .camera = camera,
                .passMask =
                    static_cast<RenderPass::ID>(layer.passMask & ~RenderPass::PointLightShadow)
            }
        );
        if (!layer.lightBatch)
            continue;
        layer.lightBatch->upload();
        engine.submitRender(
            IndirectRenderContext{
                .pool = layer.pool.get(),
                .batch = layer.lightBatch.get(),
                .material = &m_material,
                .camera = camera,
                .passMask = RenderPass::PointLightShadow
            }
        );
    }

    m_skybox.render(engine, camera);
    //std::cout << "Rendered chunks: " << m_chunks.size() << "\n";
}

void World::updateChunk(ChunkID id, bool urgent) {
    Job job = [this, id] {
        std::unique_lock<std::mutex> lock(m_mutex);
        auto it = m_chunks.find(id);
        if (it == m_chunks.end()) {
            return;
        }
        std::shared_ptr<Chunk> chunk = it->second;
        if (!chunk)
            return;

        lock.unlock();
        chunk->m_queued = Chunk::Remesh::None;
        // A job overtaken by an urgent one, or by the chunk's load, finds nothing to do.
        if ((chunk->m_dirty & Chunk::DirtyBit) && chunk->generated())
            chunk->generateMesh();
    };
    if (urgent)
        m_genPool.addUrgent(std::move(job));
    else
        m_genPool.add(std::move(job));
}

void World::setBlock(
    const ChunkID& chID, const glm::ivec3& pos, BlockID blockID, std::optional<BlockState> state
) {
    std::shared_ptr<Chunk> chunk = nullptr;
    std::optional<BlockState> oldState = std::nullopt;
    BlockID oldBlock = Block::AirID;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_chunks.find(chID);
        if (it == m_chunks.end())
            return;

        chunk = it->second;

        oldBlock = chunk->m_data->getBlock(pos);
        if (const BlockState* s = chunk->m_data->getState(pos))
            oldState = *s;

        if (state.has_value()) {
            chunk->m_data->setBlock(pos, blockID, state.value());
        } else {
            chunk->m_data->setBlock(pos, blockID);
        }

        if (blockID == Block::AirID)
            chunk->m_data->clearState(pos);

        chunk->markDirty();
        checkAndUpdateSurroundingChunks(chID, pos);
    }

    const BlockState* placedState =
        state.has_value() && blockID != Block::AirID ? &*state : nullptr;

    if (oldBlock != Block::AirID)
        blocks.get(oldBlock)->onDestroyed(
            BlockSetContext{
                .chunk = chunk.get(),
                .position = pos,
                .state = oldState.has_value() ? &oldState.value() : nullptr
            }
        );
    blocks.get(blockID)->onPlaced(
        BlockSetContext{.chunk = chunk.get(), .position = pos, .state = placedState}
    );
    afterBlockSet(chID * m_chunkDims + pos, blockID, placedState);
}

void World::setBlock(glm::ivec3 pos, BlockID blockID, std::optional<BlockState> state) {
    ChunkID chID = extractChunkCoords(pos, m_chunkDims);
    setBlock(chID, pos, blockID, state);
}

void World::setBlock(const ChunkID& chID, const glm::ivec3& pos, MultiBlock&& multiBlock) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_chunks.find(chID);
    if (it == m_chunks.end())
        return;

    Chunk* chunk = it->second.get();
    chunk->m_data->setMultiBlock(pos, std::move(multiBlock));
    chunk->markDirty();
    checkAndUpdateSurroundingChunks(chID, pos);

    // TODO onPlaced?
    afterBlockSet(chunk->position() + pos, Block::MultiblockID, nullptr);
}

void World::setBlock(glm::ivec3 pos, MultiBlock&& multiBlock) {
    ChunkID chID = extractChunkCoords(pos, m_chunkDims);
    setBlock(chID, pos, std::move(multiBlock));
}

MultiBlock* World::getMultiBlock(const ChunkID& chID, const glm::ivec3& pos) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_chunks.find(chID);
    if (it == m_chunks.end())
        return nullptr;
    return it->second->m_data->getMultiBlock(pos);
}

MultiBlock* World::getMultiBlock(glm::ivec3 pos) {
    ChunkID chID = extractChunkCoords(pos, m_chunkDims);
    return getMultiBlock(chID, pos);
}


void World::checkAndUpdateSurroundingChunks(const ChunkID& chID, const glm::ivec3& pos) {
    glm::ivec3 surroundingBlocks[] = {
        {pos.x - 1, pos.y, pos.z},
        {pos.x + 1, pos.y, pos.z},
        {pos.x, pos.y - 1, pos.z},
        {pos.x, pos.y + 1, pos.z},
        {pos.x, pos.y, pos.z - 1},
        {pos.x, pos.y, pos.z + 1}
    };
    // Cache chunk pointer to avoid redundant lookups when multiple neighbors are in same chunk
    Chunk* chunk = nullptr;
    for (auto& blockPos : surroundingBlocks) {
        blockPos += chID * m_chunkDims;
        ChunkID blockChID = getChunkID(blockPos, m_chunkDims);
        if (!chunk || blockChID != chunk->id()) {
            auto it = m_chunks.find(blockChID);
            if (it != m_chunks.end()) {
                chunk = it->second.get();
                chunk->markDirty();
            }
        }
    }
}

void World::update(float dt) {
    // Dirty and urgent stay set until a build starts; m_queued keeps a waiting chunk from being queued again.
    std::vector<std::pair<ChunkID, bool>> dirtyChunks;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const ChunkID& pos : m_loadedChunks) {
            auto it = m_chunks.find(pos);
            if (it == m_chunks.end() || !it->second->generated())
                continue;
            Chunk& chunk = *it->second;
            const uint8_t dirty = chunk.m_dirty;
            if (!(dirty & Chunk::DirtyBit))
                continue;
            const bool urgent = dirty & Chunk::UrgentBit;
            const Chunk::Remesh queued = chunk.m_queued;
            if (queued == Chunk::Remesh::Urgent || (queued == Chunk::Remesh::Normal && !urgent))
                continue;
            chunk.m_queued = urgent ? Chunk::Remesh::Urgent : Chunk::Remesh::Normal;
            dirtyChunks.push_back({pos, urgent});
        }
    }

    for (const auto& [id, urgent] : dirtyChunks) {
        updateChunk(id, urgent);
    }
}

std::shared_ptr<Chunk> World::createChunk(const ChunkID& id) {
    return std::make_shared<Chunk>(this, id, std::make_unique<DenseGrid>(m_chunkDims));
}

void World::setDirectionalShadowMaps(gl::TextureArray& directionalShadowMaps) {
    m_material.setTexture(1, &directionalShadowMaps, "shadowMap");
}

void World::setAmbientLight(const AmbientLight& ambientLight) {
    m_ambientLight = ambientLight;
}

void World::setOmniShadowMaps(gl::CubeMapArray& omniShadowMaps) {
    m_material.setTexture(2, &omniShadowMaps, "omniShadowMaps");
}

void World::setDirectionalLight(DirectionalLight&& directionalLight) {
    m_directionalLight = std::move(directionalLight);
}