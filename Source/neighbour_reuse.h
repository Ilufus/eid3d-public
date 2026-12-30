#pragma once
// The last complete neighbour set kept across worlds on one landscape (x64
// D3D12 host only; the state and its rules are in neighbour_maps.cpp). Every
// call here is on the renderer thread, where the last GPU references drop.
#ifdef _WIN64
#include "d3d12_frame.h"
namespace owned {
struct NeighbourPiece;
struct TerrainFaceGrid;
struct TerrainFaceAtlas;
// d3d12_frame.cpp: an upload whose finished allocation later adoptions share.
void neighbour_reuse_upload(const D3D12PreparedUploadRef& item) noexcept;
void neighbour_reuse_texture(D3D12PreparedUpload& item,const D3D12TextureRef& resident) noexcept;
// Its copy was recorded (no upload memory held); adds a buffer's size to bytes.
bool neighbour_upload_finished(const D3D12PreparedUploadRef& item,std::uint64_t& bytes) noexcept;
// Takes an adopted piece into the kept set (left alone when it cannot be kept).
void neighbour_remember_piece(std::unique_ptr<NeighbourPiece>& item) noexcept;
// A reload of the same map whose restarted stream compared every file equal
// and holds the whole kept set untaken. confirmed only looks; keep then settles
// that stream: the renderer's `adopted` neighbours stay registered and the set
// stays kept. False: nothing changed.
bool neighbour_maps_adopted_confirmed(std::uint64_t epoch,std::size_t adopted) noexcept;
bool neighbour_maps_keep_adopted(std::uint64_t epoch,std::size_t adopted) noexcept;
// Drops the kept set until the next stream; false when nothing was kept.
bool neighbour_drop_cached_pieces() noexcept;
void neighbour_keep_face_atlas(const std::shared_ptr<const TerrainFaceAtlas>& atlas) noexcept;
std::shared_ptr<const TerrainFaceAtlas> neighbour_cached_face_atlas(const TerrainFaceGrid* grid) noexcept;
void neighbour_keep_landscape_atlas(std::uint64_t version,const std::shared_ptr<const TerrainFaceAtlas>& atlas) noexcept;
std::shared_ptr<const TerrainFaceAtlas> neighbour_landscape_atlas(std::uint64_t version) noexcept;
void neighbour_forget_atlases() noexcept;
}
#endif
