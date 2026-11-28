#include "Chunk.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <memory>
#include <ranges>
#include <utility>


#include <LWGL/buffer/Attributes.h>
#include <LWGL/indirect/IndirectTypes.h>
#include "../Globals.h"


#include "World.h"
#include "block/Block.h"
#include "block/MeshEmitContext.h"
#include "block/MultiBlock.h"
#include "block/Side.h"
#include "block/VariantBlock.h"
#include "block/Vertex.h"
#include "data/RegistryManager.h"
#include "utility/CoordUtils.h"
#include "utility/Rotation.h"


using namespace engine;

namespace {
    RegistryManager::BlockRegistryT& blocks = RegistryManager::Blocks();
}

Chunk::Chunk(World* world, ChunkID coords, std::unique_ptr<IChunkData> data)
    : m_world(world),
      m_coords(coords),
      m_data(std::move(data)) {}

Chunk::~Chunk() {}

void Chunk::populateTerrainData() {
    if (m_generated || m_data->populated)
        return;

    m_world->m_generator->populate(*this);
    m_data->populated = true;
}

bool Chunk::generateMesh() {
    bool expected = false;
    if (!m_generatingMesh.compare_exchange_strong(expected, true))
        return false;

    m_dirty = 0;

    {
        std::lock_guard lock(m_backMutex);
        for (auto& layer : m_renderLayers)
            layer.clear();
        m_meshReady = false;
    }
    for (auto& layer : m_renderLayers)
        layer.back.reserve(layer.front.size());

    glm::ivec3 chunkBlockCoords = m_coords * m_data->dims;

    for (int x = 0; x < m_data->dims.x; x++) {
        for (int y = 0; y < m_data->dims.y; y++) {
            for (int z = 0; z < m_data->dims.z; z++) {
                if (m_data->getBlock({x, y, z}) == Block::AirID)
                    continue;

                glm::ivec3 pos(x, y, z);

                BlockID blockID = m_data->getBlock(pos);
                const Block* block = RegistryManager::Blocks().get(blockID);

                if (!block) {
                    // Block not found in registry, skip, TODO render pink/black block missing texture?
                    continue;
                }

                const BlockState* state = m_data->getState(pos);

                if (block->overridesMesh()) {
                    block->appendMesh(
                        MeshEmitContext{
                            .block = block,
                            .state = state,
                            .posInChunk = pos,
                            .worldPos = pos + chunkBlockCoords,
                            .neighbours = getNeighbouringBlocks(pos),
                            .storage = &m_renderLayers[block->layer()].write()
                        },
                        *m_world
                    );
                    continue;
                }

                if (auto variant = dynamic_cast<const VariantBlock*>(block)) {
                    generateMeshForBlock(variant, pos, state, chunkBlockCoords);
                } else if (block->isMultiblock()) {
                    MultiBlock* multi = m_data->getMultiBlock(pos);
                    generateMeshForBlock(multi, pos, state, chunkBlockCoords);
                } else {
                    generateMeshForBlock(block, pos, state, chunkBlockCoords);
                }
            }
        }
    }

    m_neighbourCache.fill(nullptr);
    m_neighbourCacheResolved = 0;

    m_generated = true;
    m_meshReady = true;
    m_generatingMesh = false;
    afterGenerated();
    return true;
}

void Chunk::markDirty() {
    m_dirty.fetch_or(World::UrgentEdits::active() ? DirtyBit | UrgentBit : DirtyBit);
}

const Block* Chunk::getBlock(glm::ivec3 pos, BlockState** state) {
    BlockID blockID = !m_data->populated
                          ? m_world->m_generator->voxelAt(pos + m_coords * m_data->dims)
                      : state ? m_data->getBlockAndState(pos, *state)
                              : m_data->getBlock(pos);
    return RegistryManager::Blocks().get(blockID);
}

void Chunk::setBlock(const glm::ivec3& pos, BlockID block) {
    BlockState* oldState = m_data->getState(pos);
    BlockID oldBlock = m_data->getBlock(pos);
    if (oldBlock != Block::AirID)
        blocks.get(oldBlock)->onDestroyed(
            BlockSetContext{.chunk = this, .position = pos, .state = oldState}
        );

    m_data->setBlock(pos, block);
    if (block == Block::AirID) {
        m_data->clearState(pos);
    }

    blocks.get(block)->onPlaced(BlockSetContext{.chunk = this, .position = pos, .state = nullptr});
    m_world->afterBlockSet(position() + pos, block, nullptr);
    markDirty();
}

void Chunk::setBlock(const glm::ivec3& pos, BlockID block, BlockState state) {
    BlockState* oldState = m_data->getState(pos);
    BlockID oldBlock = m_data->getBlock(pos);
    if (oldBlock != Block::AirID)
        blocks.get(oldBlock)->onDestroyed(
            BlockSetContext{.chunk = this, .position = pos, .state = oldState}
        );

    m_data->setBlock(pos, block, state);
    if (block == Block::AirID) {
        m_data->clearState(pos);
    }

    BlockState* setState = m_data->getState(pos);
    blocks.get(block)->onPlaced(BlockSetContext{.chunk = this, .position = pos, .state = setState});
    m_world->afterBlockSet(position() + pos, block, setState);
    markDirty();
}

void Chunk::setBlock(const glm::ivec3& pos, MultiBlock&& multiBlock) {
    m_data->setMultiBlock(pos, std::move(multiBlock));

    // TODO onPlaced?
    m_world->afterBlockSet(position() + pos, Block::MultiblockID, nullptr);
    markDirty();
}

void Chunk::uploadVertices(const LayerPools& pools) {
    if (m_meshReady) {
        std::lock_guard lock(m_backMutex);
        if (m_meshReady) {
            for (auto& layer : m_renderLayers)
                layer.moveToFront();
            m_meshReady = false;
        }
    }

    if (!m_generated)
        return;

    for (size_t layer = 0; layer < pools.size(); ++layer)
        if (pools[layer])
            m_renderLayers[layer].uploadToPool(*pools[layer]);
}

void Chunk::releaseVertices(const LayerPools& pools) {
    for (size_t layer = 0; layer < pools.size(); ++layer)
        if (pools[layer])
            m_renderLayers[layer].releaseFromPool(*pools[layer]);
}

glm::mat4 Chunk::modelMatrix() const {
    return glm::translate(glm::mat4(1.0f), static_cast<glm::vec3>(m_coords * m_data->dims));
}


Chunk::GeometryState Chunk::calculateGeometryState(
    const Block* block, const BlockState* state
) const {
    float angle = 0.0f;
    glm::vec3 axis = glm::vec3(0, 1, 0);
    calculateRotationFromState(state, block, angle, axis);
    return GeometryState{
        .axis = axis,
        .angle = angle,
    };
}


bool ChunkID::operator==(const ChunkID& other) const {
    return x == other.x && y == other.y && z == other.z;
}

std::ostream& operator<<(std::ostream& os, const ChunkID& chID) {
    return os << "ChunkID(" << chID.x << ", " << chID.y << ", " << chID.z << ")";
}

std::string ChunkID::toString() const {
    return std::to_string(x) + "_" + std::to_string(y) + "_" + std::to_string(z);
}

const Chunk* Chunk::cachedNeighbour(const ChunkID& id) const {
    glm::ivec3 offset = glm::ivec3(id) - glm::ivec3(m_coords);
    if (offset == glm::ivec3(0))
        return this;
    if (glm::any(glm::greaterThan(glm::abs(offset), glm::ivec3(1))))
        return nullptr;

    glm::ivec3 slot = offset + 1;
    const uint32_t index = slot.x + slot.y * 3 + slot.z * 9;
    // A chunk created mid-build lists this one as a pre-existing neighbour and dirties it.
    if (!(m_neighbourCacheResolved & (1u << index))) {
        m_neighbourCache[index] = std::as_const(*m_world).getChunk(id);
        m_neighbourCacheResolved |= 1u << index;
    }
    const auto& neighbour = m_neighbourCache[index];
    return neighbour && neighbour->populated() ? neighbour.get() : nullptr;
}

void Chunk::generateMeshForGeometry(const MeshGenContext& ctx) {
    for (auto f : ctx.geometry->faces()) {
        if (glm::abs(ctx.geometryState.angle) > std::numeric_limits<float>::epsilon() * 2) {
            f.rotate(ctx.geometryState.axis, ctx.geometryState.angle);
        }

        if (f.cull) {
            glm::ivec3 localPos = ctx.worldPos + f.cullDir;
            const ChunkID neighbourID = extractChunkCoords(localPos, m_data->dims);
            const Chunk* neighbour = cachedNeighbour(neighbourID);
            if (!m_world->canSeeFace(*ctx.block, neighbour, localPos))
                continue;
        }

        f.translate(ctx.posInChunk);

        const TexID material = ctx.block->material().forTag(f.tag);
        for (Vertex v : f.vertices) {
            v.data(material, 0);
            ctx.storage.add(v);
        }

        if (f.doubleSided) [[unlikely]] {
            for (Vertex v : f.vertices | std::views::reverse) {
                v.data(material, 0);
                ctx.storage.add(v);
            }
        }
    }
}

void Chunk::generateMeshForBlock(
    const Block* block,
    glm::ivec3 pos,
    const BlockState* state,
    const glm::ivec3& chunkBlockCoords
) {
    LayerData& storage = m_renderLayers[block->layer()].write();

    MeshGenContext ctx{
        .block = block,
        .geometry = block->geometry(),
        .geometryState = calculateGeometryState(block, state),
        .storage = storage,
        .posInChunk = pos,
        .worldPos = pos + chunkBlockCoords,
    };
    generateMeshForGeometry(ctx);
}

void Chunk::generateMeshForBlock(
    const VariantBlock* block,
    glm::ivec3 pos,
    const BlockState* state,
    const glm::ivec3& chunkBlockCoords
) {
    Neighbours neighboringBlocks = getNeighbouringBlocks(pos);
    // TODO somehow distinguish between opaque and transparent geometries? or just use the base block layer?
    LayerData& storage = m_renderLayers[block->layer()].write();

    GeometryState geoState = calculateGeometryState(block, state);
    if (geoState.angle != 0.0f) {
        neighboringBlocks.rotate(
            block->facingUp() ? Side::Up : Side::North, getSide(state->facing())
        );
    }

    for (auto geo : block->getGeometries(neighboringBlocks)) {
        MeshGenContext ctx{
            .block = block,
            .geometry = geo,
            .geometryState = geoState,
            .storage = storage,
            .posInChunk = pos,
            .worldPos = pos + chunkBlockCoords
        };
        generateMeshForGeometry(ctx);
    }
}

void Chunk::generateMeshForBlock(
    const MultiBlock* block,
    glm::ivec3 pos,
    const BlockState* state,
    const glm::ivec3& chunkBlockCoords
) {
    for (auto subBlock : block->blocks()) {
        generateMeshForBlock(
            RegistryManager::Blocks().get(subBlock.blockID),
            pos,
            subBlock.state.has_value() ? &subBlock.state.value() : nullptr,
            chunkBlockCoords
        );
    }
}

Neighbours Chunk::getNeighbouringBlocks(glm::ivec3 pos) const {
    Neighbours neighbours;

    for (Side side : IterateSides) {
        size_t index = static_cast<size_t>(side);
        glm::ivec3 localPos = position() + pos + sideDirection(side);
        const Chunk* chunk = cachedNeighbour(extractChunkCoords(localPos, m_data->dims));

        const BlockState* state = nullptr;
        neighbours.sides[index] =
            chunk ? chunk->m_data->getBlockAndState(localPos, state) : InvalidBlockID;
        neighbours.facings[index] = state ? state->facing() : glm::vec3(0.0f);
    }
    return neighbours;
}

void Chunk::serialize(std::ostream& out) const {
    m_data->serialize(out);
}

void Chunk::deserialize(std::istream& in) {
    m_data->deserialize(in);
}