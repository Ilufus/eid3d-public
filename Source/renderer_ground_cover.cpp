// Renderer-owned procedural ground cover: grass tufts, flowers, reeds,
// pebbles, stones, twigs, logs, dead bushes, leaves, snow piles, shells,
// kelp and seagrass. Nothing in the game draws or owns it.
//
// GPU-driven, no CPU instance data: every frame a compute pass walks the 4 m
// cells of a window around the eye, rejects cells outside the frustum and
// places candidates by a deterministic hash of cell, rule and index. Each
// candidate reads the shared area classes of the ambient particles (terrain
// type, liquid layer, leafy-tree count; ambient_particles.h), the ground and
// liquid-surface heights, per-metre shore/swamp/snow fields and a terrain
// colour map built once per terrain source from the game's own atlases.
// Survivors are thinned by eye distance (survivors grow), frustum-culled,
// bent by nearby units and appended per mesh; the per-mesh counts are the
// instance counts of indirect draws. Pools grow from a non-blocking count
// readback: sized by demand, never capped.
//
// Pass: opaque world colour after terrain and before the static objects and
// liquids (flush_native_static). Lit with the shared world light and point
// lights, receives the sun cascades, writes the AO ambient share, fogged with
// the border fog and world atmosphere. Casts sun shadows into the close maps
// by ground_cover_shadows (draw_ground_cover_shadows).
#include "graphics_settings.h"
#include "ground_cover.h"
#include "contact_blend.h"
#include "ground_cover_surface.h"
#include "ground_cover_interaction.h"
#include "ground_cover_wood.h"
#include "ground_cover_snow.h"
#include "ground_cover_cave.h"
#include "desert_plants_mesh.h"
#include "hosted_plants.h"
#include "ambient_occlusion.h"
#include "ambient_terrain_grids.h"
#include "liquid_surf.h"
#include "neighbour_client.h"
#include "neighbour_maps.h"
#include "neighbour_piece.h"
#include "ground_cover_neighbour.h"
#include "owned_asset_loader.h"
#include "owned_terrain_decode.h"
#include "owned_resource_runtime.h"
#include "terrain2_cover.h"
#include "renderer.h"
#include "engine_bridge.h"
#include "world_fog.h"
#include "world_texture_sampler.h"
#include "static_lod.h"
#include "../ThirdParty/meshoptimizer/src/meshoptimizer.h"
#include <unordered_map>
#include <d3dcompiler.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <set>
#include <future>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace owned {
namespace {
using namespace ground_cover;
static_assert(gm_count == Renderer::kGroundCoverMeshes, "renderer pool count follows the mesh table");
// The shaders' per-mesh arrays follow the mesh table (owned_ground_cover_shader_source
// passes these sizes and the far-mesh ids as defines). The real limits:
// gcFinalizeCS walks every mesh in one 64-lane group, and the sun caster mesh
// masks (gcPass.y/z, gc_shadow_caster_mask) are 64 bits.
constexpr unsigned kGcMeshRows = (gm_count + 3) / 4;  // GcFrame gcCapacity/gcBase uint4 rows
constexpr unsigned kGcCullRows = (gm_count + 1) / 2;  // GcCull gcCullMesh float4 rows (two meshes a row)
static_assert(gm_count <= 64, "gcFinalizeCS lanes and the 64-bit caster mesh masks");
// Per-cell rule masks: one bit per rule (gcCellMasks, R32G32 or R32G32B32A32).
using GcRuleMask = Renderer::GcRuleMask;
constexpr unsigned kGcRuleWords = unsigned(std::tuple_size<GcRuleMask>::value);
static_assert(kGroundCoverRuleCount == Renderer::kGroundCoverRules && kGroundCoverRuleCount <= kGcRuleWords * 32,
              "the renderer's rule mask follows the rule table");
// The placement kernels' rule prefix (gcPrefix): a class's rules (at most 64,
// the GcPlace constants) or every rule of the table (gcNeighbourCS).
constexpr unsigned kGcPrefixSize = unsigned(std::max<std::size_t>(64, kGroundCoverRuleCount)) + 1;
constexpr DXGI_FORMAT kGcRuleMaskFormat = kGcRuleWords == 2 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_UINT;

constexpr double kGroundCoverSecondsPerSegment = ground_cover::kSecondsPerSegment; // the ambient particles' game-clock scale
constexpr float kCellSize = 4.0f;
constexpr UINT kTrailTexelsPerCell = 32; // 12.5 cm world-anchored texels; R16, GPU-only
// Count readback words: per mesh pool demand (gcFinalizeCS).
// Candidates one class round holds at least (a round never passes its split
// by more than one cell); the stage buffers hold one round. Rounds per class
// at most 64 (gcScanCS kGcMaxRounds).
constexpr UINT kGcRoundSlots = 131072, kGcMaxRounds = 64;
// One dispatch dimension: the stage buffers never outgrow what one indirect
// dispatch of 64-thread groups can walk (D3D11 limit).
constexpr UINT kGcStageLimit = 65535u * 64u;
constexpr char kGroundCoverShader[] = R"(
struct GcRule{uint mesh;uint areas;uint zones;uint field;float density;float scaleMin;float scaleMax;float jitter;
 float sxMin;float sxMax;float szMin;float szMax;float3 tint;float ownMix;float3 own;float frost;
 float clumpFreq;float clumpLo;float clumpHi;float nearTrees;float align;float normalBlend;float sink;float contact;
 float blendHeight;float material;float lodNear;float lodFar;float fieldA;float fieldB;float palette;uint flags;
 float farKeep;float growMax;float cluster;float bury;};
struct GcVertex{float3 p;float3 n;float4 c;float2 uv;float2 ex;};
// root xyz, scale | yaw cos/sin, stretch x/z, terrain normal xy, push xy (f16 pairs) |
// terrain tint rgba8 (a flatten), own rgba8 (a own mix) | ground z, blend height/contact, packed bytes, hash
struct GcInstance{float4 root;uint4 shape;uint4 color;uint4 extra;};
struct GcFootprint{float4 rectangle;float4 effect;};
cbuffer GcFrame:register(b11){
 row_major float4x4 gcClip;float4 gcPlanes[6];
 float4 gcEye;float4 gcWindow;float4 gcGrid;float4 gcQuality;float4 gcWind;float4 gcSwitches;
 float4 gcFogRange;float4 gcFogControl;float4 gcFogColor;float4 gcBarkRect;float4 gcEndRect;float4 gcStoneRect;
 float4 gcView;   // x farthest visible ground (cover limit)
 float4 gcWind2;  // x gust intensity, y gust pulse, z terrain full-sun comparison, w last frame's sway clock (gcEye.w then)
 float4 gcTrailWindow; // world-XY origin, inverse extent
 float4 gcTrailStep;   // xy previous-state texel shift (scroll), z press, w release this frame
 float4 gcObjectWindow; // current mask world origin and inverse extent
 float4 gcFogSeam;float4 gcFogCurve;float4 gcFogSpanLo;float4 gcFogSpanHi; // neighbour seam fog (neighbour_fog.h)
 // Neighbour map pass: placement reads the neighbour's grids in its own map
 // metres; xyz is their world origin (0 for the active map), w 1 selects the
 // far meshes only.
 float4 gcOrigin;
 uint4 gcCapacity[GC_MESH_ROWS];uint4 gcBase[GC_MESH_ROWS];
 // Rendered pieces for neighbour cover's own band (neighbour_fog_piece_constants).
 float4 gcFogPieceInfo;float4 gcFogPieces[NEIGHBOUR_FOG_PIECES];
 uint4 gcSnowMaterials;
 // Snow trails (snow_trails.h): the field window (snowTrailRaw) and its
 // update step: xy previous-state texel shift, z game seconds elapsed.
 float4 gcSnowWindow;float4 gcSnowStep;
 // Active tiles (readers) and the tiles the update writes (active and
 // their neighbours; all after a window move), bit y*10+x.
 uint4 gcSnowTiles;uint4 gcSnowWrite;
 // x: byte offset of this placement pass's state in gcOverflow (the active
 // map's pass first, then each neighbour's).
 uint4 gcPass;
 // Placement: x candidate and y survivor capacity of a round, z jobs per
 // class (the window's cells), w window rows.
 uint4 gcStage;
 // x: round split (the candidate capacity less the largest cell).
 uint4 gcRound;
 // The soft shelter map (gcShelter, t70; filter_native_rain_shelter): map x/y
 // are rows 0 and 1 (.x*x+.y*y+.z), depth to height row 2 (.y-d*.x); row
 // 0 .w 1 while it is bound.
 float4 gcShelterRow[3];
 // Screen-size thinning of the far LOD (gcFarPixelKeep): x the
 // inverse of the target height in pixels (0: off), y the smallest share of
 // the far LOD density it keeps. z: the reach of the large Suslanger plants
 // (desert shrubs and cacti, lod_near >= 70) beyond the cover limit, to full
 // fog (0: none; the active desert map at Ultra, a reported issue).
 float4 gcFarThin;
};
// gcDrawTraced (D3D12 guide twins): 1 while rt_direct_lights or rt_indirect_light lights this frame's cover.
cbuffer GcDraw:register(b12){uint gcDrawBase;uint gcDrawTraced;uint2 gcDrawPadding;};
// Placement kernels (compute only; b12 is free there): the global rule
// indices this kernel walks, in table order. The rule index keeps hashing
// every candidate exactly as one all-rules pass did.
// gcClassSlot: this class's 16 bytes in the stage counters.
cbuffer GcPlace:register(b12){uint gcClassCount;uint gcClassSlot;uint2 gcClassPadding;uint4 gcClassRules[GC_CLASS_RULE_ROWS];};
cbuffer GcPaint:register(b13){uint gcPaintMaterial;uint gcPaintTilesX;uint gcPaintTilesY;uint gcPaintTexels;};
// Vertex programs (GC_VS) keep their inputs below t25: the lamp loop reads
// the point-shadow pages there (t25 on).
#if defined(GC_VS) && !defined(EID3D12)
StructuredBuffer<GcVertex> gcVertices:register(t2);
StructuredBuffer<GcInstance> gcInstances:register(t3);
#else
StructuredBuffer<GcVertex> gcVertices:register(t27);
StructuredBuffer<GcInstance> gcInstances:register(t28);
#endif
// Per pool slot, per frame (gcPrepCS): fog as colour*w+rgb, x cloud
// shadow, y wind sway, z rain wetness (shelter and snow aware); all depend
// on the instance position only.
struct GcDrawInput{float4 fog;float4 extra;};
#ifdef EID3D12
StructuredBuffer<GcDrawInput> gcDrawInputs:register(t67);
#else
StructuredBuffer<GcDrawInput> gcDrawInputs:register(t4);
#endif
RWStructuredBuffer<GcDrawInput> gcDrawInputOut:register(u6);
Texture2D<uint> gcArea:register(t29);
Texture2D<float> gcSurface:register(t30);
#if defined(GC_POINT_SHADOW_RECEIVER)||(defined(GC_VS)&&!defined(EID3D12))
Texture2D<float> gcGround:register(t0);
#else
Texture2D<float> gcGround:register(t31);
#endif
Texture2D<float4> gcFields:register(t32);
#if defined(GC_POINT_SHADOW_RECEIVER)||(defined(GC_VS)&&!defined(EID3D12))
Texture2D<float4> gcColor:register(t1);
#else
Texture2D<float4> gcColor:register(t33);
#endif
StructuredBuffer<GcRule> gcRules:register(t34);
#ifdef GC_POINT_SHADOW_RECEIVER
Texture2D gcBark:register(t2);
#else
Texture2D gcBark:register(t36);
#endif
#ifdef GC_POINT_SHADOW_RECEIVER
Texture2D gcStone:register(t3);
#else
Texture2D gcStone:register(t37);
#endif
#ifdef GC_HOSTED_ART
// Hosted plants' own art (art 5; a reported issue 3c): the map's stacked model
// textures (the lichen cards' painted crust); art 6 the cave lichen colonies'.
Texture2D gcHostedArt:register(t121);
Texture2D gcCaveArt:register(t123);
#endif
#if defined(GC_PS_KIND)&&GC_PS_KIND==5
// Plant cards (pixel kind 5): the game's own plant atlases beside gcBark
// (tree02); the art field of a vertex's uv picks one (gcPlantTexel).
Texture2D gcPlantTree04:register(t22);Texture2D gcPlantBush03:register(t23);
Texture2D gcPlantBushset01:register(t24);Texture2D gcPlantBushset02:register(t60);
#endif
struct GcTile{float2 uv00;float2 uv10;float2 uv01;float2 uv11;uint material;uint3 tilePadding;};
StructuredBuffer<GcTile> gcTiles:register(t38);
Texture2D gcAtlas:register(t39);
Texture2D<float> gcSea:register(t41);
// Base terrain type (ETERRTYPE) per 2 m tile, without overlays or liquid layers.
Texture2D<uint> gcBaseType:register(t43);
#ifdef GC_POINT_SHADOW_RECEIVER
Texture2D<float> gcTrail:register(t5);
#else
Texture2D<float> gcTrail:register(t44);
#endif
StructuredBuffer<GcFootprint> gcFootprints:register(t45);
// The previous smoothed trail state (ping-pong partner or the outgrown texture).
Texture2D<float> gcTrailPrevious:register(t46);
Texture2D<float2> gcTrailSources:register(t49);
// Snow trails for the vertex and placement stages (the pixel stage reads
// nativeSnowTrail at t8; t51 there is a point-shadow page).
#ifdef GC_VS
Texture2D<float2> gcSnowTrail:register(t6);
#else
Texture2D<float2> gcSnowTrail:register(t51);
#endif
struct GcSnowSegment{float2 a;float2 b;float halfWidth;float depth;float berm;float along;uint seed;uint3 padding;};
StructuredBuffer<GcSnowSegment> gcSnowSegments:register(t52);
Texture2D<float2> gcSnowPrevious:register(t53);
// Rendered terrain rectangles and their zone classes; 32 bytes per piece.
struct GcZonePiece{float4 bounds;uint zone;uint3 padding;};
StructuredBuffer<GcZonePiece> gcZonePieces:register(t50);
float gcZoneWeight(float2 world,uint zones){
 uint count,stride;gcZonePieces.GetDimensions(count,stride);
 float total=0,accepted=0;
 [loop]for(uint i=0;i<count;++i){
  GcZonePiece piece=gcZonePieces[i];
  float2 delta=max(max(piece.bounds.xy-world,world-piece.bounds.zw),0);
  // Eight metres inside either adjoining piece, equal mixture at the seam.
  float w=1-smoothstep(0,8,length(delta));
  total+=w;if(((zones>>piece.zone)&1u)!=0)accepted+=w;
 }
 return total>0?accepted/total:0;
}
// Independent deciduous, conifer and woody influence, from placed MOB models.
Texture2D<float4> gcTreesMap:register(t47);
#ifdef GC_POINT_SHADOW_RECEIVER
Texture2D<float> gcObjectMask:register(t4);
#else
Texture2D<float> gcObjectMask:register(t48);
#endif
#ifdef GC_POINT_SHADOW_RECEIVER
// Snow art and cover masks use the same clamp/filter state. Keep one live
// declaration: FXC rejects two samplers occupying s8 in the pixel entry.
#define gcClamp contactSampler
#else
SamplerState gcClamp:register(s8);
#endif
SamplerState gcWrap:register(s9);
RWStructuredBuffer<GcInstance> gcInstanceOut:register(u0);
RWByteAddressBuffer gcArgs:register(u1);
RWByteAddressBuffer gcCounts:register(u2);
RWTexture2D<float4> gcColorOut:register(u3);
// Per pass and mesh, 8 bytes: demand this frame (every instance placed,
// before the pool), and 1 - keep fraction (float) from the previous frame.
RWByteAddressBuffer gcOverflow:register(u4);
// Per pool slot, written by placement for the sun shadow pass (gcShadeCS):
// the tuft's mid height z, its ground slope xy and the blocker-search hash,
// exactly the values placement held (the instance keeps only f16 normals).
RWStructuredBuffer<uint4> gcShadeInput:register(u5);
// Per frame rise of the keep fraction once the pool fits again: thinned
// instances grow back in over a few dozen frames instead of popping.
static const float kGcOverflowRecover=.02;

static const uint kGcWater=6,kGcSwamp=5,kGcSnow=4,kGcDry=2,kGcSand=3,kGcBladesFar=GC_MESH_BLADES_FAR;
// Instance extra.z bits 20-29: a near/far mesh crossfade (gcBuildOf): bits
// 20-27 the dither cut (0-255), 28 the far side, 29 crossfading.
static const uint kGcFadeFar=0x10000000u,kGcFadeOn=0x20000000u;
uint gcHash(uint x){x^=x>>16;x*=0x7feb352du;x^=x>>15;x*=0x846ca68bu;x^=x>>16;return x;}
float gcRand(inout uint s){s=gcHash(s+0x9e3779b9u);return (s&0xffffffu)*(1.0/16777216.0);}
float gcLattice(int2 p,uint seed){return (gcHash(uint(p.x)*73856093u^uint(p.y)*19349663u^seed)&0xffffffu)*(1.0/16777216.0);}
// The bilinear helpers below walk their corners in constant-bound loops
// (one inlined corner each) and keep the original lerp order exactly.
float gcNoise(float2 p,uint seed){
 int2 i=int2(floor(p));float2 f=p-i;f=f*f*(3-2*f);
 float row0=0,row1=0;
 [loop]for(int y=0;y<2;++y){
  float a=0,b=0;
  [loop]for(int x=0;x<2;++x){float v=gcLattice(i+int2(x,y),seed);if(x==0)a=v;else b=v;}
  if(y==0)row0=lerp(a,b,f.x);else row1=lerp(a,b,f.x);
 }
 return lerp(row0,row1,f.y);
}
)" R"(
float gcFbm(float2 p,uint seed){
 float o0=0,o1=0;
 [loop]for(uint o=0;o<2;++o){
  if(o==0)o0=gcNoise(p,seed)*.65;else o1=gcNoise(p*2.3,seed+7)*.35;
 }
 return o0+o1;
}
float2 gcMapMetres(){return gcGrid.xy*2;}
float gcVertexDepth(int2 v){
 uint w,h;gcGround.GetDimensions(w,h);
 if(any(v<0)||v.x>=int(w)||v.y>=int(h))return 0;
 return gcSurface.Load(int3(v,0))-gcGround.Load(int3(v,0));
}
uint gcAreaAt(int2 t){if(any(t<0)||t.x>=int(gcGrid.x)||t.y>=int(gcGrid.y))return 0xffu;return gcArea.Load(int3(t,0));}
uint gcBaseTypeRaw(int2 t){if(any(t<0)||t.x>=int(gcGrid.x)||t.y>=int(gcGrid.y))return 0xffu;return gcBaseType.Load(int3(t,0));}
// ETERRTYPE of the base tile (0xff: none); upper bits mark cover families.
uint gcBaseTypeAt(int2 t){uint v=gcBaseTypeRaw(t);return v==0xffu?v:(v&15u);}
// Base tile whose atlas slot has a sand corner family (ambient_terrain_grids.h
// kSandFamilyType); set once the map's tile families load.
bool gcSandFamilyAt(int2 t){uint v=gcBaseTypeRaw(t);return v!=0xffu&&(v&16u)!=0;}
// The area class of the base terrain type (ambient_particles.h area_from_terrain_type).
uint gcTypeArea(uint type){
 if(type==0xffu)return 0xffu;
 if(type==0)return 1;if(type==5||type==11)return 2;if(type==3)return 3;
 if(type==9||type==10||type==12)return 4;if(type==14)return 5;if(type==6)return 6;if(type==13)return 7;return 0;
}
// Land cover classifies the resolved ground (base tile); underwater cover the
// liquid class (only where that liquid actually lies over the ground). Beach
// wrack (fd_beach) also counts sand-family tiles as sand.
uint gcSurfaceArea(int2 t,bool underwater,bool beach){
 if(underwater){uint v=gcAreaAt(t);return v==0xffu?0xffu:(v&15u);}
 if(beach&&gcSandFamilyAt(t))return kGcSand;
 uint type=gcBaseTypeAt(t);
 // A plain editor soil/paving family can carry a grassy ETERRTYPE. Keep
 // liquid, snow and sand exclusions; mixed/unclassified slots keep their type.
 if((gcBaseTypeRaw(t)&32u)!=0&&(type==0u||type==5u||type==11u))return 0;
 return gcTypeArea(type);
}
// Share of soil/paving/rock at p from the base tile's bare world corners
// (bits 8-11, ambient_terrain_grids.h terrain_cover_types), bilinear across
// the tile so neighbouring tiles meet on their shared corners; 0 until the
// map's tile families load and for unassigned corners.
float gcBareShare(float2 p){
 uint v=gcBaseTypeRaw(int2(floor(p*.5)));
 if(v==0xffu)return 0;
 uint m=v>>8;float2 f=frac(p*.5);
 return lerp(lerp(float(m&1u),float((m>>1)&1u),f.x),lerp(float((m>>2)&1u),float((m>>3)&1u),f.x),f.y);
}
float gcIn(uint areas,int2 t,bool underwater,bool beach){uint v=gcSurfaceArea(t,underwater,beach);return v==0xffu?0:float((areas>>v)&1u);}
bool gcOwnsPoint(float2 p,float2 mapSize){return all(p>=0)&&all(p<mapSize);}
float2 gcCoverageTile(float2 p,float2 grid){return clamp(p*.5-.5,0,grid-1);}
// Rule coverage bilinear between tile centres: soft edges instead of the 2 m tile grid.
float gcCoverage(uint areas,float2 p,bool underwater,bool beach){
 // Extend the boundary tile to its actual edge; outside is not an empty tile.
 float2 t=gcCoverageTile(p,gcGrid.xy);int2 i=int2(floor(t));float2 f=t-i;
 float row0=0,row1=0;
 [loop]for(int y=0;y<2;++y){
  float a=0,b=0;
  [loop]for(int x=0;x<2;++x){float v=gcIn(areas,i+int2(x,y),underwater,beach);if(x==0)a=v;else b=v;}
  if(y==0)row0=lerp(a,b,f.x);else row1=lerp(a,b,f.x);
 }
 return lerp(row0,row1,f.y);
}
// Terrain 2.0 (terrain2_cover.h; gcQuality.z 1: the active map with terrain2
// on): land cover classes from the 2.0 ground's own blended materials, the
// share of each area class (0-3 slice 0, 4-7 slice 1), bilinear at 25 cm.
// Unbound until its pass ran: no land cover then.
Texture2DArray<float4> gcT2Classes:register(t62);
bool gcT2On(){return gcQuality.z>0;}
float gcT2Coverage(uint areas,float2 p){
 float2 uv=p/gcMapMetres();
 float4 lo=gcT2Classes.SampleLevel(gcClamp,float3(uv,0),0),hi=gcT2Classes.SampleLevel(gcClamp,float3(uv,1),0);
 return dot(lo,float4((uint4(areas,areas>>1,areas>>2,areas>>3)&1u)))+dot(hi,float4((uint4(areas>>4,areas>>5,areas>>6,areas>>7)&1u)));
}
float3 gcTreeInfluence(float2 p){return gcTreesMap.SampleLevel(gcClamp,p/gcMapMetres(),0).rgb;}
// Actual height-field cliffs and projected static footprints supply walls.
// Two perpendicular contacts identify corners for web tufts.
float4 gcCaveWall(float2 p){
 float nearest=5,corner=0;float2 direction=0,first=0;float z=gcHeight(gcGround,p);
 // Loops, not unrolled: the unrolled 8x4 walk with its break took about
 // 3500 instruction slots and 270 temporaries (register spill, a reported issue).
 [loop]for(uint k=0;k<8;++k){
  float2 dir=float2(cos(k*.78539816),sin(k*.78539816));
  [loop]for(uint j=0;j<4;++j){
   float radius=.5*exp2(float(j));float2 q=p+dir*radius;
   if(any(q<0)||any(q>=gcMapMetres()))continue;
   bool wall=gcHeight(gcGround,q)>z+radius*.8||gcObjectMask.SampleLevel(gcClamp,(q-gcObjectWindow.xy)*gcObjectWindow.zw,0)>.95;
   if(!wall)continue;
   if(nearest==5)first=dir;
   if(abs(dot(first,dir))<.3)corner=1;
   if(radius<nearest){nearest=radius;direction=dir;}
   break;
  }
 }
 return float4(nearest,direction,corner);
}
float4 gcFieldsAt(float2 p){return gcFields.SampleLevel(gcClamp,p/gcMapMetres(),0);}
// Ground height above the first water surface down the shore field (the
// direction of the nearest water line); 1e9 when none lies within reach.
static const float kGcKelpSlopeCos=.9397,kGcKelpAboveWater=.8; // ground_cover.h kelp_ground
float gcAboveWater(float2 p,float ground,float shore){
 const float2 g=float2(gcFieldsAt(p+float2(.5,0)).r-gcFieldsAt(p-float2(.5,0)).r,gcFieldsAt(p+float2(0,.5)).r-gcFieldsAt(p-float2(0,.5)).r);
 if(dot(g,g)<1e-10)return 1e9;
 const float2 dir=-normalize(g);
 [loop]for(float r=.5;r<=shore+2;r+=.5){
  const float2 q=p+dir*r;
  if(any(q<0)||any(q>=gcMapMetres()))break;
  const float s=gcHeight(gcSurface,q);
  if(s-gcHeight(gcGround,q)>.05)return ground-s;
 }
 return 1e9;
}
float3 gcTerrainColor(float2 p,float level){
 float3 c=gcColor.SampleLevel(gcClamp,p/gcMapMetres(),level).rgb;
 return c;
}
uint gcPack2(float a,float b){return f32tof16(a)|(f32tof16(b)<<16);}
float2 gcUnpack2(uint v){return float2(f16tof32(v&0xffffu),f16tof32(v>>16));}
uint gcPackColor(float4 c){uint4 u=uint4(saturate(c)*255+.5);return u.x|(u.y<<8)|(u.z<<16)|(u.w<<24);}
float4 gcUnpackColor(uint v){return float4(v&255,(v>>8)&255,(v>>16)&255,v>>24)/255.0;}
bool gcOutside(float3 c,float radius){
 [unroll]for(uint k=0;k<6;++k)if(dot(gcPlanes[k].xyz,c)+gcPlanes[k].w< -radius)return true;
 return false;
}
)" R"(
// Sun blocker gap for contact-hardening shadows on this instance (world
// metres from the receiver to the mean blocker; 0 when nothing blocks): the
// world filter's blocker search (cascade, receiver plane on the terrain
// gradient, bias, search width) once per instance at its mid height instead
// of in every fragment. 8 taps on a disk turned by the instance hash.
// Settings permutations (selected per frame from the renderer's state; a
// program without the define keeps the runtime test): GC_SUN_SOFT soft
// shadows (shadow_softness > 0), GC_SUN_FAR the far shadow maps (shadow_far).
bool gcSunSoft(){
#ifdef GC_SUN_SOFT
 return GC_SUN_SOFT!=0;
#else
 return shadowBias[5].z>.5;
#endif
}
bool gcSunFar(){
#ifdef GC_SUN_FAR
 return GC_SUN_FAR!=0;
#else
 return shadowBias[4].z>.5;
#endif
}
// slice: nativeShadowSlice(worldPosition), shared with gcSunVisibilityIn.
float gcSunGap(uint slice,float3 worldPosition,float2 groundSlope,uint hash){
 [branch]if(shadowControl.x==0||!gcSunSoft())return 0;
 if(slice==5||(shadowControl.x&(1u<<slice))==0)return 0;
 float4 light=mul(shadowLight[slice],float4(worldPosition,1));float3 coordinate=light.xyz/light.w;
 if(abs(coordinate.x)>1||abs(coordinate.y)>1||coordinate.z<0||coordinate.z>1)return 0;
 float3 dx=mul((float3x3)shadowLight[slice],float3(1,0,groundSlope.x)),dy=mul((float3x3)shadowLight[slice],float3(0,1,groundSlope.y));
 float side=max(1.0,(float)shadowControl.z),halfSide=.5*side;
 dx.xy*=float2(halfSide,-halfSide);dy.xy*=float2(halfSide,-halfSide);
 float3 plane=cross(dx,dy);
 if(plane.z==0||!all(isfinite(plane)))return 0;
 float2 depthStep=-plane.xy/plane.z;
 if(!all(isfinite(depthStep)))return 0;
 float texelWorld=max(shadowBias[slice].x,1e-6);
 float bias=.5*shadowBias[slice].x*shadowBias[slice].y;
 float2 texel=float2(coordinate.x*.5+.5,.5-coordinate.y*.5)*side;
 float radius=slice>=3&&gcSunFar()?min(1.5,.5/texelWorld):1.5;
 float search=clamp(shadowBias[5].y/texelWorld,max(2.0,radius),24.0);
 const float2 golden=float2(-.73736887,.67549029);
 float2 direction;sincos((hash&0xffffu)*(6.2831853/65536.0),direction.y,direction.x);
 float blockers=0,blockerDepth=0;
 [unroll]for(uint k=0;k<8;++k){
  float2 at=clamp(texel+direction*(sqrt((k+.5)/8)*search),.5,side-.5);
  float stored=shadowDepth.Load(int4(int2(at),slice,0));
  if(stored<coordinate.z+dot(depthStep,floor(at)+.5-texel)-bias){blockers+=1;blockerDepth+=stored;}
  direction=float2(direction.x*golden.x-direction.y*golden.y,direction.x*golden.y+direction.y*golden.x);
 }
 return blockers>0?max(coordinate.z-blockerDepth/blockers,0)/max(shadowBias[slice].y,1e-12):0;
}
// Kept fraction at a distance: full near, thinning to the far LOD density that
// lasts to the farthest visible ground (cover never fades out of the view).
// Screen-size floor: beyond lod_far a rule keeps its far LOD
// density only while its survivors (grown) stand at least the target height
// on screen; farther, the floor falls with the square of their height in
// pixels (the same number of tufts per screen area), never below
// gcFarThin.y of it, and survivors grow by the inverse square root so the
// covered area stays. A function of eye distance and the projection's
// vertical scale only: turning the camera changes nothing.
float gcFarPixelKeep(GcRule r,float d){
 if(gcFarThin.x<=0||r.farKeep>=1)return 1;
 const float pixels=length(gcClip[1].xyz)/length(gcClip[3].xyz)*.5*gcGrid.w; // per metre at 1 m
 const float tall=r.scaleMax*r.szMax*min(rsqrt(r.farKeep),r.growMax)*pixels/max(d,1e-3);
 const float k=tall*gcFarThin.x;
 return clamp(k*k,gcFarThin.y,1);
}
float gcKeep(GcRule r,float d){
 return max(r.farKeep*gcFarPixelKeep(r,d),1-smoothstep(r.lodNear*gcQuality.x,r.lodFar*gcQuality.x,d));
}
// Visible share of a far-LOD instance (thin < farKeep) under the screen-size
// floor: 1 until its own cut distance (where the floor falls to its thinning
// value, never nearer than where the distance thinning alone cuts it), then
// a dithered fade over the last fifth of that distance.
float gcFarPixelFade(GcRule r,float thin,float d){
 if(gcFarThin.x<=0||thin>=r.farKeep||thin<r.farKeep*gcFarThin.y)return 1;
 // gcFarPixelKeep's distance where (A/d)^2 = thin/farKeep.
 const float pixels=length(gcClip[1].xyz)/length(gcClip[3].xyz)*.5*gcGrid.w;
 const float a=r.scaleMax*r.szMax*min(rsqrt(r.farKeep),r.growMax)*pixels*gcFarThin.x;
 const float t=.5-sin(asin(saturate(thin)*2-1)/3); // where 1-smoothstep = thin
 const float n=r.lodNear*gcQuality.x,f=r.lodFar*gcQuality.x;
 const float cut=max(a*sqrt(r.farKeep/max(thin,1e-6)),n+t*(f-n));
 return 1-smoothstep(.8*cut,cut,d);
}
// Size share of a thinned instance at eye distance d: it is cut where gcKeep
// falls to its thinning value (the inverse of gcDensityKeep's smoothstep) and
// grows in over the 30% of the thinning range nearer than that, several
// metres of camera travel (the former .12 band of keep was 2-3 m
// and read as popping). Instances the far LOD always keeps stay full size.
float gcThinGrow(GcRule r,float thin,float d){
 if(thin<r.farKeep)return 1;
 const float t=.5-sin(asin(saturate(thin)*2-1)/3); // 3t^2-2t^3 = 1-thin
 const float n=r.lodNear*gcQuality.x,f=r.lodFar*gcQuality.x,cut=n+t*(f-n);
 // Large cover (lod_near >= 70 m and cave roots, the renderer's large shadow
 // casters) stays full size inside lod_near: the growth starts there at the
 // earliest, over at least 5% of the range (0.7% of instances, those cut
 // within that of lod_near, start just inside it).
 const bool large=r.lodNear>=70||r.mesh==22u;
 const float start=large?min(max(cut-.3*(f-n),n),cut-.05*(f-n)):cut-.3*(f-n);
 return 1-smoothstep(start,cut,d);
}

float gcTrailCoverage(float2 p){
 if(gcView.w==0)return 0;
 float2 uv=(p-gcTrailWindow.xy)*gcTrailWindow.zw;
 if(any(uv<0)||any(uv>=1))return 0;
 uint w,h;gcTrail.GetDimensions(w,h);
 // Point lookup: no filtering can spread pressing outside a visible print.
 return gcTrail.Load(int3(int2(floor(uv*float2(w,h))),0));
}

// snowTrailSlope (snow_trails.h) with one inlined field read.
float2 gcSnowTrailSlope(float2 p){
 const float d=1/gcSnowWindow.z;float4 h=0;
 [loop]for(uint k=0;k<4;++k){
  const float v=snowTrailHeight(snowTrailRaw(gcSnowTrail,gcSnowWindow,gcSnowTiles,p+(k==0?float2(d,0):k==1?float2(-d,0):k==2?float2(0,d):float2(0,-d))));
  if(k==0)h.x=v;else if(k==1)h.y=v;else if(k==2)h.z=v;else h.w=v;
 }
 return float2(h.x-h.y,h.z-h.w)*(.5*gcSnowWindow.z);
}
struct GcObjectOut{float4 p:SV_Position;float2 local:TEXCOORD0;nointerpolation float2 halfSize:TEXCOORD1;};
GcObjectOut gcObjectVS(uint vertex:SV_VertexID,uint instance:SV_InstanceID){
 const float2 corners[6]={float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
 GcFootprint f=gcFootprints[instance];GcObjectOut o;
 o.local=corners[vertex]*(f.rectangle.zw+.2);o.halfSize=f.rectangle.zw;
 float2 world=f.rectangle.xy+o.local;
 o.p=float4((world-gcObjectWindow.xy)*gcObjectWindow.zw*float2(2,-2)+float2(-1,1),0,1);return o;
}
float gcObjectPS(GcObjectOut i):SV_Target{
 float2 edge=max(abs(i.local)-i.halfSize,0);
 return 1-smoothstep(0,.2,length(edge));
}

struct GcTrailOut{float4 p:SV_Position;float2 local:TEXCOORD0;
 nointerpolation float4 rectangle:TEXCOORD1;nointerpolation float4 effect:TEXCOORD2;};
GcTrailOut gcTrailVS(uint vertex:SV_VertexID,uint instance:SV_InstanceID){
 const float2 corners[6]={float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
 GcFootprint f=gcFootprints[instance];
 float2 texel=gcView.yz;
 float2 margin=.5*float2(abs(f.effect.x)*texel.x+abs(f.effect.y)*texel.y,
                        abs(f.effect.y)*texel.x+abs(f.effect.x)*texel.y);
 float2 local=corners[vertex]*(f.rectangle.zw+margin);
 float2 world=f.rectangle.xy+float2(local.x*f.effect.x-local.y*f.effect.y,local.x*f.effect.y+local.y*f.effect.x);
 GcTrailOut o;o.p=float4((world-gcTrailWindow.xy)*gcTrailWindow.zw*float2(2,-2)+float2(-1,1),0,1);
 o.local=local;o.rectangle=f.rectangle;o.effect=f.effect;return o;
}
// Previous state at this world texel; the window scrolls in whole texels.
float gcTrailBefore(float2 position){
 uint w,h;gcTrailPrevious.GetDimensions(w,h);
 int2 t=int2(position)+int2(gcTrailStep.xy);
 return any(t<0)||t.x>=int(w)||t.y>=int(h)?0:gcTrailPrevious.Load(int3(t,0));
}
// Compose current source strength/marker coverage, then recover the old field
// only where no current marker owns the deformation.
float4 gcTrailFullVS(uint vertex:SV_VertexID):SV_Position{
 float2 u=float2((vertex<<1)&2,vertex&2);return float4(u*float2(2,-2)+float2(-1,1),0,1);
}
float gcTrailDecayPS(float4 p:SV_Position):SV_Target{
 float2 source=gcTrailSources.Load(int3(int2(p.xy),0));
 return gcTrailRecovery(gcTrailBefore(p.xy),source.x,source.y,gcTrailStep.w);
}
)" R"(
// Trail ground share at p: snow and snowballs (base types 9, 12; never ice,
// 10), bilinear between tile centres so a trail fades out where the snow
// ends; plus soft sand at 60% depth, by material identity: the soft sand
// family corners (bits 12-15, terrain_tile_soft_sand), bilinear across the
// tile like the bare corners. Wet, hard and mixed sands take none.
float gcSnowTile(int2 t){uint v=gcBaseTypeAt(t);return v==9u||v==12u?1:0;}
float gcSoftSandShare(float2 p){
 uint v=gcBaseTypeRaw(int2(floor(p*.5)));
 if(v==0xffu)return 0;
 uint m=v>>12;float2 f=frac(p*.5);
 return lerp(lerp(float(m&1u),float((m>>1)&1u),f.x),lerp(float((m>>2)&1u),float((m>>3)&1u),f.x),f.y);
}
// Snow kept on grass under the shelter map's cover (1 open, 0 under a roof
// or crown): the same pre-filtered snow cover as the world surfaces
// (nativeShelterCover, shelterBlurCS), so blades under a crown stay green
// (ce0fedee user note). Raw map (row 2 w): a plain height test.
Texture2D<float4> gcShelter:register(t70);
float gcShelterKeep(float3 p){
 [branch]if(gcShelterRow[0].w<.5)return 1;
 float2 n=float2(dot(gcShelterRow[0].xy,p.xy)+gcShelterRow[0].z,dot(gcShelterRow[1].xy,p.xy)+gcShelterRow[1].z);
 if(any(abs(n)>=1))return 1;
 uint w,h;gcShelter.GetDimensions(w,h);
 float2 c=float2(n.x*.5+.5,.5-.5*n.y)*float2(w,h)-.5;
 int2 base=int2(floor(c));float2 f=c-base;
 bool raw=gcShelterRow[2].w>.5;
 float4 s=0;
 [unroll]for(uint k=0;k<4;++k){
  float4 m=gcShelter.Load(int3(clamp(base+int2(k&1u,k>>1),int2(0,0),int2(w-1,h-1)),0));
  float weight=(k&1u?f.x:1-f.x)*(k>>1?f.y:1-f.y);
  s+=weight*(raw?(m.r>=1?0:saturate((gcShelterRow[2].y-m.r*gcShelterRow[2].x-p.z-.3)/.6)):m);
 }
 [branch]if(raw)return 1-saturate(s.r);
 float top=s.a>1e-4?s.b/s.a:1;
 return 1-saturate(s.g*saturate((gcShelterRow[2].y-top*gcShelterRow[2].x-p.z-.3)/.6));
}
float gcSnowGround(float2 p){
 float2 t=gcCoverageTile(p,gcGrid.xy);int2 i=int2(floor(t));float2 f=t-i;
 float snow=lerp(lerp(gcSnowTile(i),gcSnowTile(i+int2(1,0)),f.x),lerp(gcSnowTile(i+int2(0,1)),gcSnowTile(i+int2(1,1)),f.x),f.y);
 // Snow built up by a snowfall (gcSnowStep.w, the cover) takes trails on any
 // ground, as deep as the cover is thick (c71 user note).
 return max(max(snow,.6*gcSoftSandShare(p)),saturate(gcSnowStep.w*1.2));
}
// One capsule per unit step, MAX-composed into the field (snow_trails.h).
struct GcSnowOut{float4 p:SV_Position;float2 world:TEXCOORD0;nointerpolation float4 ends:TEXCOORD1;nointerpolation float3 shape:TEXCOORD2;nointerpolation float2 path:TEXCOORD3;};
GcSnowOut gcSnowStampVS(uint vertex:SV_VertexID,uint instance:SV_InstanceID){
 const float2 corners[6]={float2(-1,-1),float2(1,-1),float2(-1,1),float2(-1,1),float2(1,-1),float2(1,1)};
 GcSnowSegment s=gcSnowSegments[instance];
 float2 ab=s.b-s.a;float l=length(ab);
 float2 u=l>1e-5?ab/l:float2(1,0),v=float2(-u.y,u.x);
 float reach=2.3*s.halfWidth+2/gcSnowWindow.z;
 float2 world=(s.a+s.b)*.5+u*corners[vertex].x*(l*.5+reach)+v*corners[vertex].y*reach;
 GcSnowOut o;o.p=float4((world-gcSnowWindow.xy)*(gcSnowWindow.z/gcSnowWindow.w)*float2(2,-2)+float2(-1,1),0,1);
 o.world=world;o.ends=float4(s.a,s.b);o.shape=float3(s.halfWidth,s.depth,s.berm);o.path=float2(s.along,asfloat(s.seed));return o;
}
float2 gcSnowStampPS(GcSnowOut i):SV_Target{return snowTrailStamp(i.world,i.ends.xy,i.ends.zw,i.shape,i.path)*gcSnowGround(i.world);}
// The previous field moved to the new window origin and filled in by the
// elapsed game seconds; texels new to the window start untouched. Only the
// written tiles are drawn: one quad per tile, collapsed when its bit is off.
float4 gcSnowTileVS(uint vertex:SV_VertexID,uint instance:SV_InstanceID):SV_Position{
 const float2 corners[6]={float2(0,0),float2(1,0),float2(0,1),float2(0,1),float2(1,0),float2(1,1)};
 if(((gcSnowWrite[instance>>5]>>(instance&31u))&1u)==0)return float4(2,2,2,1);
 float2 t=(float2(instance%10u,instance/10u)+corners[vertex])*.1;
 return float4(t*float2(2,-2)+float2(-1,1),0,1);
}
float2 gcSnowRecoverPS(float4 p:SV_Position):SV_Target{
 int2 t=int2(p.xy)+int2(gcSnowStep.xy);uint w,h;gcSnowPrevious.GetDimensions(w,h);
 return any(t<0)||t.x>=int(w)||t.y>=int(h)?0:snowTrailRecover(gcSnowPrevious.Load(int3(t,0)),gcSnowStep.z);
}
float2 gcTrailPS(GcTrailOut i):SV_Target{
 const float target=gcPressTexel(i.local,i.rectangle.zw,i.effect,gcView.yz);
 const float before=gcTrailBefore(i.p.xy);
 // Live and retained body stamps share the same immediate radial press.
 float pressed=i.effect.w!=0?target:min(before+gcTrailStep.z,target);
 float4 full=i.effect;full.z=1;
 float marked=i.effect.w<0&&gcPressTexel(i.local,i.rectangle.zw,full,gcView.yz)>0?1:0;
 return float2(pressed,marked);
}

)" R"(
groupshared uint gcPrefix[GC_PREFIX_SIZE]; // every rule of a class, or of the table (gcNeighbourCS), plus one
groupshared uint gcCellVisible;
groupshared uint gcCellZones;
groupshared float gcCellNear;
// Sun shadow for cover fragments: the world filter's cascade choice, bias,
// minimum footprint, penumbra width and Vogel disks (rotated per pixel, and
// per frame while the temporal shadow history integrates them, exactly like
// world pixels), but 4+4 taps (8+8 at high quality) instead of 8+12 (16+24).
// Cover joins the history, so the integrated penumbra matches the terrain's.
// Receiver plane: the terrain under the cover, never the blade's own facing.
// Cover casts no shadow, so the ground is the only surface it can self-shadow
// against, and a thin blade's screen-derivative plane extrapolates its depth
// far off across the kernel (taps flip fully lit or fully shadowed).
float gcSunFilter(uint slice,float3 worldPosition,float2 groundSlope,float2 rotation,float gap,uint taps){
 float4 light=mul(shadowLight[slice],float4(worldPosition,1));float3 coordinate=light.xyz/light.w;
 if(abs(coordinate.x)>1||abs(coordinate.y)>1||coordinate.z<0||coordinate.z>1)return 1;
 float3 dx=mul((float3x3)shadowLight[slice],float3(1,0,groundSlope.x)),dy=mul((float3x3)shadowLight[slice],float3(0,1,groundSlope.y));
 float side=max(1.0,(float)shadowControl.z),halfSide=.5*side;
 dx.xy*=float2(halfSide,-halfSide);dy.xy*=float2(halfSide,-halfSide);
 float3 plane=cross(dx,dy);
 if(plane.z==0||!all(isfinite(plane)))return 1;
 float2 depthStep=-plane.xy/plane.z;
 if(!all(isfinite(depthStep)))return 1;
 float texelWorld=max(shadowBias[slice].x,1e-6);
 float bias=.5*shadowBias[slice].x*shadowBias[slice].y;
 float2 texel=float2(coordinate.x*.5+.5,.5-coordinate.y*.5)*side;
 float radius=slice>=3&&gcSunFar()?min(1.5,.5/texelWorld):1.5;
 // nativeVogel(k,n,rotation) without per-tap sincos: each step turns the
 // direction by the golden angle.
 const float2 golden=float2(-.73736887,.67549029);
 // Contact hardening from a blocker gap (gcSunGap): the penumbra width
 // varies over metres, a tuft spans centimetres. Gap 0: the fixed disk.
 [branch]if(gcSunSoft()&&gap>0){
  float search=clamp(shadowBias[5].y/texelWorld,max(2.0,radius),24.0);
  radius=clamp(gap*shadowBias[5].x/texelWorld,radius,search);
 }
 // The world's filter disk is turned 1.3 rad from its search disk.
 float2 direction=float2(rotation.x*.26749883-rotation.y*.96355819,rotation.x*.96355819+rotation.y*.26749883);
 float visibility=0;
 [loop]for(uint t=0;t<taps;++t){
  float2 offset=direction*(sqrt((t+.5)/taps)*radius);
  visibility+=nativeShadowPlaneTap(slice,side,texel+offset,texel,coordinate.z-bias,depthStep);
  direction=float2(direction.x*golden.x-direction.y*golden.y,direction.x*golden.y+direction.y*golden.x);
 }
 return visibility/taps;
}
// The world visibility's cascade and far-map blending around gcSunFilter.
float gcSunVisibilityIn(uint slice,float3 worldPosition,float2 groundSlope,uint seed,float gap,uint taps){
 if(slice==5)return 1;
 if((shadowControl.x&(1u<<slice))==0)return gcSunFar()?-1:1;
 float2 rotation;
 // The world's per-pixel rotation decorrelated neighbouring pixels: on 1-4 px
 // blades a wide penumbra disk then missed the texture cache on every tap
 // (about 1.1 ms of ground_cover_draw at 4K, a reported issue). One disk per tuft,
 // the same per-frame jitter.
 sincos(nativeShadowRotation(float2(seed&4095u,(seed>>12)&4095u),true),rotation.y,rotation.x);
 float visibility=gcSunFilter(slice,worldPosition,groundSlope,rotation,gap,taps);
 if(!gcSunFar())return visibility;
 float4 light=mul(shadowLight[slice],float4(worldPosition,1));
 float edge=max(abs(light.x),abs(light.y))/light.w;
 float blend=smoothstep(.75,1-7.0/max(1.0,(float)shadowControl.z),edge);
 if(slice==4)return lerp(visibility,1,blend);
 if(slice<3&&shadowBias[slice].w>shadowBias[slice].z)
  blend=max(blend,smoothstep(shadowBias[slice].z,shadowBias[slice].w,mul(shadowCamera[slice],float4(worldPosition,1)).w));
 if(blend<=0)return visibility;
 // The first enabled coarser map containing the point, then one filter
 // (a filter call per unrolled candidate inlined gcSunFilter five times).
 uint coarse=5;
 [loop]for(uint coarser=0;coarser<5;coarser++){
  [branch]if(coarse==5&&coarser>slice&&(shadowControl.x&(1u<<coarser))!=0&&nativeShadowContains(coarser,worldPosition))coarse=coarser;
 }
 if(coarse==5)return lerp(visibility,1,blend);
 return lerp(visibility,gcSunFilter(coarse,worldPosition,groundSlope,rotation,gap,taps),blend);
}
float gcSunVisibility(float3 worldPosition,float2 groundSlope,uint seed,float gap,uint taps){
 return gcSunVisibilityIn(nativeShadowSlice(worldPosition),worldPosition,groundSlope,seed,gap,taps);
}
// Share of a cover fragment's sun visibility taken from its tuft's own
// contact-hardening value (placement) rather than its per-pixel fixed-disk
// filter: 0 for contact-hard edges (filter radius under 8 cm, penumbra under
// ~16 cm, sharp across a near tuft), 1 from 20 cm (penumbra ~40 cm and wider
// varies little across a 0.3-0.7 m tuft). 0 without soft shadows.
float gcTuftShadowShare(float gap){return gcSunSoft()?smoothstep(.08,.2,gap*shadowBias[5].x):0;}
)" R"(
// Placement kernels: one per rule class (GC_PLACE_*), each dispatched over
// only its own rules (GcPlace) and compiled with only the features those
// rules use. The renderer assigns every rule to the kernel whose features
// cover it (place_kernel_for); a statically absent feature is one none of
// the kernel's rules can reach, so every rule places exactly as in a single
// all-features pass.
#if defined(GC_PLACE_GRASS)
#define GC_F_EDGE 1
#define GC_F_CLUSTER 1
#define GC_F_FAR 1
#define GC_F_TRAIL 1
#define GC_F_PAL1 1
#elif defined(GC_PLACE_TALL)
#define GC_F_FAR 1
#define GC_F_TRAIL 1
#elif defined(GC_PLACE_DEBRIS)
#define GC_F_PAL23 1
#elif defined(GC_PLACE_WALL)
#define GC_F_WALL 1
#elif defined(GC_PLACE_BEACH)
#define GC_F_BEACH 1
#elif defined(GC_PLACE_PILE)
#define GC_F_PILE 1
#elif defined(GC_PLACE_NEIGHBOUR)
// Neighbour maps: every rule in one kernel, never trails (none on neighbours).
#define GC_F_EDGE 1
#define GC_F_CLUSTER 1
#define GC_F_FAR 1
#define GC_F_PAL1 1
#define GC_F_PAL23 1
#define GC_F_WALL 1
#define GC_F_BEACH 1
#define GC_F_PILE 1
#endif
// GC_DESERT: the Suslanger clump programs (cells, debris placement and build,
// neighbour), run only on maps whose cell masks hold clump rules; every other
// map runs the programs compiled without it.
#ifdef GC_DESERT
#define GC_F_DESERT 1
#if defined(GC_PLACE_DEBRIS)&&!defined(GC_F_TRAIL)
#define GC_F_TRAIL 1 // the desert grass tufts part round units like every tuft
#endif
#endif
#ifndef GC_F_DESERT
#define GC_F_DESERT 0
#endif
#ifndef GC_F_EDGE
#define GC_F_EDGE 0
#endif
#ifndef GC_F_CLUSTER
#define GC_F_CLUSTER 0
#endif
#ifndef GC_F_FAR
#define GC_F_FAR 0
#endif
#ifndef GC_F_TRAIL
#define GC_F_TRAIL 0
#endif
#ifndef GC_F_PAL1
#define GC_F_PAL1 0
#endif
#ifndef GC_F_PAL23
#define GC_F_PAL23 0
#endif
#ifndef GC_F_WALL
#define GC_F_WALL 0
#endif
#ifndef GC_F_BEACH
#define GC_F_BEACH 0
#endif
#ifndef GC_F_PILE
#define GC_F_PILE 0
#endif
// Placement runs every frame, staged so no program spills or
// carries the whole rule set:
// - gcCellsCS tests every window cell once (height box, frustum, nearest
//   eye distance, zones) and appends each visible cell to the job list of
//   every class with candidate slots there;
// - gcScanCS splits each class's jobs into rounds that fit the stage
//   buffers (every slot of a round can become a candidate: exact);
// - per class and round, gcPlaceCS walks a job's slots (position, zone,
//   object footprint, distance thinning, surface class, coverage),
//   gcHabitatCS applies the habitat, gcBuildCS sizes, colours, bends and
//   appends the instance.
// Neighbour maps run the same three stages fused in one kernel per map
// (gcNeighbourCS): their few far-mesh candidates do not pay for staging.
// Every stage function runs the original statements in their original
// order, so each candidate draws the same random sequence and places exactly
// as one all-rules pass did.
struct GcCandidate{float2 p;uint seed;uint rule;float thin;float keep;float ground;float depth;uint here;uint patch;uint2 padding;};
struct GcSurvivor{float2 p;uint seed;uint rule;float thin;float keep;float ground;float depth;uint here;uint patch;
 float canopy;float swamp;float3 n;float3 terrain;float2 wall;};
// A visible cell of one class: cell (x | y << 16), nearest eye distance,
// zone classes within 8 m, and its candidate slots in that class.
struct GcCellJob{uint cell;float near;uint zones;uint slots;};
RWStructuredBuffer<GcCellJob> gcCellJobOut:register(u6);
StructuredBuffer<GcCellJob> gcCellJobs:register(t56);
// Per class: job count (gcCellsCS), then per round (gcScanCS) the dispatch
// arguments (groups, 1, 1) and the round's first job, 16 bytes each.
RWByteAddressBuffer gcCellCountOut:register(u3);
ByteAddressBuffer gcCellCounts:register(t58);
RWByteAddressBuffer gcRoundOut:register(u7);
ByteAddressBuffer gcRounds:register(t57);
StructuredBuffer<uint> gcRuleClass:register(t59); // placement class of each rule
// Per cell (x, y) the rules that can place there (a superset of every test
// below, renderer gc_cell_rule_masks): the others are skipped, exactly.
// GC_RULE_WORDS: the mask's 32-bit words (owned_ground_cover_shader_source, from the rule table).
#if GC_RULE_WORDS<=2
Texture2D<uint2> gcCellMasks:register(t61);
#define GcRuleMask uint2
bool gcRuleMasked(uint2 mask,uint r){return ((r<32u?mask.x>>r:mask.y>>(r-32u))&1u)!=0;}
#else
Texture2D<uint4> gcCellMasks:register(t61);
#define GcRuleMask uint4
bool gcRuleMasked(uint4 mask,uint r){return ((mask[r>>5]>>(r&31u))&1u)!=0;}
#endif
static const uint kGcMaxRounds=64,kGcPlaceClasses=6;
// Per dispatch: the round of this class (gcPlaceCS).
cbuffer GcRun:register(b13){uint gcRunRound;uint3 gcRunPadding;};
RWStructuredBuffer<GcCandidate> gcCandidateOut:register(u7);
RWStructuredBuffer<GcCandidate> gcCandidateIn:register(u6);
RWStructuredBuffer<GcSurvivor> gcSurvivorOut:register(u7);
RWStructuredBuffer<GcSurvivor> gcSurvivorIn:register(u6);
RWByteAddressBuffer gcStageOut:register(u3);
ByteAddressBuffer gcStageIn:register(t54);
// Stage input index for this thread, or false past the stage's count.
// Stage counters per class and round (16 bytes each, reset once per pass).
uint gcStageSlot(){return (gcClassSlot*kGcMaxRounds+gcRunRound)*16;}
bool gcStageItem(uint index,uint capacity){return index<min(gcStageIn.Load(gcStageSlot()+12),capacity);}
// Appends to the next stage (a round never exceeds its capacity).
bool gcStageAppend(uint capacity,out uint index){
 gcStageOut.InterlockedAdd(gcStageSlot()+12,1,index);
 if(index>=capacity)return false;
 if((index&63u)==0)gcStageOut.InterlockedAdd(gcStageSlot(),1);
 return true;
}
float3 gcFlowerColor(uint i){return i==0u?float3(1,1,1):i==1u?float3(1,.85,.3):i==2u?float3(.75,.55,1):float3(1,.55,.6);}
float3 gcDryLeafColor(uint i){return i==0u?float3(.95,.78,.28):i==1u?float3(1,.88,.4):float3(.85,.62,.22);}
float3 gcTreeLeafColor(uint i){return i==0u?float3(.72,.5,.2):i==1u?float3(.82,.62,.24):i==2u?float3(.55,.52,.2):i==3u?float3(.86,.45,.16):float3(.5,.38,.2);}
// The per-frame cell test: its height box (tallest cover after growth, and
// unsampled relief), frustum, nearest eye distance and zones within 8 m.
bool gcCellTest(int2 cell,out float near,out uint zones){
 const float size=gcWindow.w;const float2 lo=cell*size,hi=lo+size;
 float zmin=1e9,zmax=-1e9;
 [loop]for(uint s=0;s<9;++s){
  float2 q=lo+float2(s%3,s/3)*size*.5;
  float g=gcHeight(gcGround,q),w=gcHeight(gcSurface,q);
  zmin=min(zmin,g);zmax=max(zmax,max(g,w));
 }
 zmin-=1;zmax+=3.5;
 float3 bmin=float3(lo,zmin)+gcOrigin.xyz,bmax=float3(hi,zmax)+gcOrigin.xyz;
 bool visible=true;
 [unroll]for(uint k=0;k<6;++k){
  float3 v=float3(gcPlanes[k].x>=0?bmax.x:bmin.x,gcPlanes[k].y>=0?bmax.y:bmin.y,gcPlanes[k].z>=0?bmax.z:bmin.z);
  if(dot(gcPlanes[k].xyz,v)+gcPlanes[k].w<0)visible=false;
 }
 float3 nearest=clamp(gcEye.xyz,bmin,bmax);
 near=length(nearest-gcEye.xyz);
 zones=0;
 if(!(visible&&near<max(gcView.x,gcFarThin.z)&&all(hi>0)&&all(lo<gcMapMetres())))return false;
 uint count,stride;gcZonePieces.GetDimensions(count,stride);
 [loop]for(uint i=0;i<count;++i){
  GcZonePiece piece=gcZonePieces[i];
  if(all(hi+gcOrigin.xy>piece.bounds.xy-8)&&all(lo+gcOrigin.xy<piece.bounds.zw+8))zones|=1u<<piece.zone;
 }
 return true;
}
// Suslanger plant clumps (rf_desert_clump; ground_cover.h kDesertSpecies,
// a reported issue). Each placement cell can hold one clump on the patch lattice,
// 0.6-1.55 m in radius (small ones commonest), its lumpy outline inside the
// cell. Baked once per map (gcClumpCS, gcClumpMap) as one word: species + 1
// (bits 0-4, 0 none), plants (5-9), the patch centre in the cell (10-15,
// 16-21: 1/63 of the cell), radius (22-26: radius rounded down, so the
// outline keeps inside the cell) and outline seed (27-31). The cell passes
// carry bits 0-9 in the job's zone word above bit 15; placement reads the
// patch from the baked word, never recomputing it per candidate. A clump stands nowhere near road (Suslanger paving) or cliffs: every
// tile of the 3x3 square round its centre's tile (at least 2 m beyond the
// centre each way, the outline reaches at most 1.94 m) is free of them.
// Presence: stands of clumps with open sand between (a ~30 m noise field),
// raised on greener ground (zone18's olive sand: its painted colour, as
// measured in 07-9f; green/red .87-.93 at red .58-.70, pale sand below .87)
// and beside the map's own trees and bushes; near lakes and rivers (never the
// sea) oasis clumps of their own species.
static const uint kGcClumpShift=16;
Texture2D<uint> gcClumpMap:register(t85);
GcPatch gcDesertPatch(int2 cell){
 const float size=gcWindow.w;
 GcPatch pc=gcPatchAt((float2(cell)+.5)*size,size,float2(.6,1.55),0x2d51c0d3u);
 const float t=(pc.radius-.6)/.95;pc.radius=.6+.95*t*sqrt(t); // never larger: still inside its margin
 return pc;
}
// Road (Suslanger's paving is road), high rock (cliffs) and no tile; stone
// and rock are natural ground there (thinner, gcDesertClump).
bool gcDesertBlocked(uint type){return type==7u||type==15u||type==0xffu;}
uint gcDesertClump(int2 cell){
 GcPatch pc=gcDesertPatch(cell);
 const int2 t0=int2(floor(pc.centre*.5));
 float stony=0;
 [loop]for(int y=-1;y<=1;++y)[loop]for(int x=-1;x<=1;++x){
  const uint type=gcBaseTypeAt(t0+int2(x,y));
  if(gcDesertBlocked(type))return 0;
  stony+=type==2u||type==4u?1:0;
 }
 const float4 fields=gcFieldsAt(pc.centre);
 // Within 7.5 m of lakes and rivers (the shore field ends at 8 m; the sea
 // mask's bays stay out): lush, larger clumps (user 2026-11-20).
 const bool oasis=fields.g<=.5&&fields.r*8<7.5;
 if(oasis)pc.radius=.6+.95*pow(saturate((pc.radius-.6)/.95),1.0/3); // t^1.5 back to t^.5: never larger than 1.55
 float presence=.95;
 if(!oasis){
  const float2 world=pc.centre+gcOrigin.xy;
  const float stand=smoothstep(.38,.6,gcFbm(world*(1.0/30)+float2(7.1,-3.3),0x51a7du));
  float green=0;
  [loop]for(uint k=0;k<9;++k){
   const float2 at=pc.centre+(k?4*float2(cos(k*.785398),sin(k*.785398)):0);
   const float4 c=gcColor.SampleLevel(gcClamp,at/gcMapMetres(),2);
   if(c.a>=.5)green+=smoothstep(.85,.87,c.g/max(c.r,1e-3))*smoothstep(.70,.66,c.r);
  }
  const float trees=saturate(dot(gcTreeInfluence(pc.centre),1));
  presence=min(lerp(.1,.85,stand)*(.75+.5*smoothstep(.5,3,green))+.35*trees,.95);
 }
 // Rocky ground keeps a steady scatter of clumps wherever the stand field is
 // (user 2026-11-19: more on stone ground; its shrubs and cacti, see below).
 presence=max(presence,.35*stony/9);
 const float stoneShare=stony/9;
 const uint2 centre=uint2(round(saturate(pc.centre/gcWindow.w-float2(cell))*63));
 // Away from water a clump stands alone (user 2026-11-20: far fewer, spaced
 // well apart): each 3x3 block of cells offers one cell of its corner 2x2,
 // so two clumps stand at least two cells (8 m) apart; by water every cell.
 bool spaced=oasis;
 if(!oasis){
  const int2 b=int2(floor(float2(cell)/3));
  const uint h=gcPatchHash(uint(b.x)*0x8da6b343u^uint(b.y)*0xd8163841u);
  spaced=all(cell-b*3==int2(h&1u,(h>>1)&1u));
 }
 // The offered cell holds its clump half as often again (user 2026-11-20:
 // a little denser), most on thin ground; stands were near the cap already.
 const float clumps=spaced?min(presence*(oasis?1:1.5),.95)*gcSwitches.z:0; // gcSwitches.z: the map's clump presence (desert_clump_presence)
 if(pc.chance>=clumps){
  // Between the clumps, most cells hold three to six loose grass tufts,
  // fewer on stone and in the Necromancer's Desert (user 2026-11-20: more
  // basic grass between clumps): a clump with no dominant plant, only the
  // two grasses of its host (needle grass, drinn or seed heads).
  if(pc.chance-clumps>=(1-clumps)*.9*(1-.5*stoneShare)*gcSwitches.z)return 0;
  const uint g=pc.id&255u;
  return (g<128u?6u:g<205u?2u:7u)|((3u+((pc.id>>16)&255u)%4u)<<12)|(centre.x<<15)|(centre.y<<21)|(31u<<27);
 }
 // Stony ground: as many clumps, more of the woody shrubs and cacti.
 float total=0;
 [loop]for(uint s=0;s<GC_DESERT_SPECIES;++s)total+=(oasis?kGcDesertSpecies[s].y:kGcDesertSpecies[s].x)*lerp(1,kGcDesertSpecies[s].w,stoneShare);
 float pick=(pc.id&0xffffu)/65536.0*total;
 uint species=0;
 [loop]for(uint s=0;s<GC_DESERT_SPECIES;++s){
  const float w=(oasis?kGcDesertSpecies[s].y:kGcDesertSpecies[s].x)*lerp(1,kGcDesertSpecies[s].w,stoneShare);
  if(w>0){species=s;if(pick<w)break;pick-=w;}
 }
 const float plants=3.14159*pc.radius*pc.radius*kGcDesertSpecies[species].z*lerp(.55,1.45,((pc.id>>16)&255u)/255.0);
 const uint4 community=kGcDesertCommunity[species];
 const uint most=GC_DESERT_MAX_PLANTS-(community.y>>8)-7u; // its companions and grass (at most 7) fit too
 const uint seed=pc.id>>27;
 const uint companions=min((community.y&255u)+(seed&3u),community.y>>8);
 // Every clump carries one more grass tuft, by water three (of at most 7).
 const uint grass=min(min((community.w&255u)+((seed>>2)&7u),community.w>>8)+(oasis?3u:1u),7u);
 return (species+1u)|(clamp(uint(round(plants*(oasis?1.04:.8))),1u,most)<<5)|(companions<<10)|(grass<<12)|(centre.x<<15)|(centre.y<<21)|
        (uint(floor((pc.radius-.6)*(31/.95)))<<27);
}
// A cell's clump patch from its baked word (gcDesertClump).
GcPatch gcDesertBakedPatch(int2 cell){
 const uint w=gcClumpMap.Load(int3(cell,0));
 GcPatch pc;pc.centre=(float2(cell)+float2((w>>15)&63u,(w>>21)&63u)/63)*gcWindow.w;
 pc.radius=.6+(w>>27)*(.95/31);pc.id=gcPatchHash(uint(cell.x)*73856093u^uint(cell.y)*19349663u);pc.chance=0;
 return pc;
}
// The clump of every cell depends only on the map (its tiles, painted
// colour, fields and trees), never on the camera: gcClumpCS bakes it once per
// map (again when its masks or paint change) and the per-frame cell passes
// read the baked word.
RWTexture2D<uint> gcClumpOut:register(u5);
[numthreads(8,8,1)]void gcClumpCS(uint3 id:SV_DispatchThreadID){
 uint w,h;gcClumpOut.GetDimensions(w,h);
 if(id.x<w&&id.y<h)gcClumpOut[id.xy]=gcDesertClump(int2(id.xy));
}
// The cell's zone word with its clump, where Suslanger plants can grow.
uint gcCellClump(int2 cell,uint zones){
 return (zones&(1u<<GC_ZONE_DESERT))!=0?zones|((gcClumpMap.Load(int3(cell,0))&0x7fffu)<<kGcClumpShift):zones;
}
// A clump rule's expected candidates in a cell: its clump's plants (none
// unless the clump is its species).
// A desert rule's part of its cell's clump community: x its plants, y the
// clump's plants before them (dominant, then companion, then grass), z all
// the clump's plants (at the cover density).
float gcDesertPlants(uint zones){
 const uint clump=zones>>kGcClumpShift;
 return (clump&31u)!=0?float(((clump>>5)&31u)+((clump>>10)&3u)+((clump>>12)&7u))*gcQuality.y:0;
}
// Plant k of a clump's n: a jittered sunflower spiral (even spacing, no two
// plants on top of each other) inside the clump's lumpy outline; the first
// plants nearest the centre, so distance thinning keeps a clump's core.
float2 gcDesertPlantPoint(GcPatch pc,float k,float n,float2 u){
 const float a=k*2.3999632+((pc.id>>8)&1023u)*.00614+(u.x-.5)*.6;
 float2 d;sincos(a,d.y,d.x);
 const float lump=1+kGcPatchLump*sin(2*a+(pc.id&255u)*.0246);
 const float rn=rsqrt(max(n,1));
 return pc.centre+d*pc.radius*lump*saturate((sqrt(k+.5)+(u.y-.5)*.35)*rn);
}
// Candidate slots of a rule in a cell: stratified by their thinning value,
// so a cell walks only the slots its nearest point can keep.
uint gcCellSlots(GcRule r,float near,uint zones){
 const float size=gcWindow.w;
 // Beyond the cover limit only the clump driver walks (its large plants).
 if(near>=gcView.x&&(r.flags&256u)==0)return 0u;
#if GC_F_DESERT
 if((r.zones&zones)==0)return 0u;
 const float expected=(r.flags&128u)!=0?((r.flags&256u)!=0?gcDesertPlants(zones):0):r.density*gcQuality.y*size*size;
 return (uint)ceil(ceil(expected)*gcKeep(r,near));
#else
 return (r.zones&zones)!=0?(uint)ceil(ceil(r.density*gcQuality.y*size*size)*gcKeep(r,near)):0u;
#endif
}
// Slots of rule ri walked in a cell: none where the rule can never place.
uint gcCellRuleSlots(int2 cell,uint ri,float near,uint zones){
 return gcRuleMasked(gcCellMasks.Load(int3(cell,0)),ri)?gcCellSlots(gcRules[ri],near,zones):0u;
}
)" R"(
// Stage 1: slot k of rule ri in a cell, up to its coverage test.
bool gcCandidateAt(int2 cell,uint ri,uint k,uint zones,out GcCandidate c){
 c=(GcCandidate)0;
 const float size=gcWindow.w;const float2 lo=cell*size;
 const float2 mapSize=gcMapMetres();
 GcRule rule=gcRules[ri];
 uint seed=gcHash(uint(cell.x)*73856093u^uint(cell.y)*19349663u^gcHash(ri*83492791u+k*2654435761u+1u));
#if GC_F_DESERT
 const bool desert=(rule.flags&128u)!=0;
#else
 const bool desert=false;
#endif
 const float expected=desert?gcDesertPlants(zones):rule.density*gcQuality.y*size*size,slots=ceil(expected);
 if(float(k)>=floor(expected)&&gcRand(seed)>=frac(expected))return false;
 const float thin=(k+gcRand(seed))/slots;
 const float2 u=float2(gcRand(seed),gcRand(seed));
 float2 p=lo+u*size;
#if GC_F_DESERT
 if(desert){
  // The driver's k-th clump plant: the dominant first (at the centre), but
  // only two in five of its plants; the rest and the companions are each one
  // of its two companions, the grass each one of two grasses (user
  // 2026-11-20: mixed clumps). It takes that species' rule (the desert rules
  // follow the driver in species order) and the same random pair.
  const uint clump=zones>>kGcClumpShift,dominant=(clump&31u)-1u;
  const float n=float((clump>>5)&31u)*gcQuality.y,companions=float((clump>>10)&3u)*gcQuality.y;
  const uint4 partners=kGcDesertPartners[dominant];
  // Grass spreads loose over a 1.9 m disc round the clump's centre (its
  // tiles are clear of road for 2 m), filling the ground between clumps
  // (user 2026-11-20); the dominant and companions keep the clump outline.
  const GcPatch pc=gcDesertBakedPatch(cell);
  const bool grass=k>=n+companions;
  const uint mix=seed>>16; // this plant's own bits
  ri+=grass?(mix&1u?partners.w:partners.y):k<max(ceil(n*.4),1.0)?dominant:(mix&2u?partners.z:partners.x);
  rule=gcRules[ri];
  float2 d;sincos(u.y*6.2831853,d.y,d.x);
  p=grass?pc.centre+d*1.9*sqrt(u.x):gcDesertPlantPoint(pc,k,max(ceil(n+companions),1.0),u);
 }
#endif
 // Clustered rules: into the patch of the candidate's lattice cell, or none.
#if GC_F_CLUSTER
 const uint cluster=(uint)rule.cluster;
#else
 const uint cluster=0;
#endif
 uint patchId=0;
 if(cluster!=0){
  const float4 shape=gcClusterShape(cluster);
  const GcPatch pc=gcPatchAt(p,shape.x,shape.yz,cluster*0x9e3779b9u);
  float presence=shape.w;
  if(cluster==1u){ // flowers: open sunny meadow and wood edges, few under trees or beside roads
   const float trees=dot(gcTreeInfluence(pc.centre).rg,1);
   presence*=(1+.6*smoothstep(.02,.2,trees)*(1-smoothstep(.3,.6,trees)))*(1-saturate(trees*1.2-.35));
   bool road=false;
   [loop]for(uint q=0;q<4;++q){
    const float2 nb=q==0?float2(1,0):q==1?float2(-1,0):q==2?float2(0,1):float2(0,-1);
    road=road||gcBaseTypeAt(int2(floor((pc.centre+2.5*nb)*.5)))==7u;
   }
   if(road)presence*=.35;
  }
  if(pc.chance>=presence)return false;
  p=gcPatchPoint(pc,float2(gcRand(seed),gcRand(seed)));patchId=pc.id;
 }
 if(!gcOwnsPoint(p,mapSize))return false;
 const float zoneWeight=gcZoneWeight(p+gcOrigin.xy,rule.zones);
 if(zoneWeight<=0||(zoneWeight<1&&gcRand(seed)>=zoneWeight))return false;
 // The object window covers the cover limit; the large Suslanger plants
 // beyond it (gcFarThin.z) read none (clamped, its edge would streak).
 const float2 objectUv=(p-gcObjectWindow.xy)*gcObjectWindow.zw;
#if GC_F_DESERT
 const float blocked=all(saturate(objectUv)==objectUv)?gcObjectMask.SampleLevel(gcClamp,objectUv,0):0;
#else
 const float blocked=gcObjectMask.SampleLevel(gcClamp,objectUv,0);
#endif
 if(blocked>=1||gcRand(seed)<blocked)return false;
 const float ground=gcHeight(gcGround,p),surface=gcHeight(gcSurface,p);
 const float dist=length(float3(p,ground)+gcOrigin.xyz-gcEye.xyz);
 // The large Suslanger plants reach on to gcFarThin.z (to full fog), the
 // rest end at the cover limit.
#if GC_F_DESERT
 if(dist>=gcView.x&&(dist>=gcFarThin.z||(rule.flags&128u)==0||rule.lodNear<70))return false;
#else
 if(dist>=gcView.x)return false;
#endif
 const float keep=gcKeep(rule,dist);
 if(thin>=keep)return false;
 const float depth=max(surface-ground,0);
 const bool underwater=((rule.areas>>kGcWater)&1u)!=0;
 // Classified from the surface actually drawn here: the base ground where it
 // is dry, the liquid only where it lies over the ground.
 if(underwater?depth<.05:depth>.02)return false;
 const int2 tile=int2(floor(p*.5));
 const bool beach=rule.field==2; // kelp, shells, conches: ETERRTYPE sand or a sand-family tile
 const uint here=gcSurfaceArea(tile,underwater,beach);
 if(here==0xffu)return false;
 // Terrain 2.0: land cover in proportion to its classes' blended share there.
 if(gcT2On()&&!underwater){if(gcRand(seed)>=gcT2Coverage(rule.areas,p))return false;}
 else{
  if(((rule.areas>>here)&1u)==0)return false;
  if(gcRand(seed)>smoothstep(.2,.75,gcCoverage(rule.areas,p,underwater,beach)))return false;
 }
 c.p=p;c.seed=seed;c.rule=ri;c.thin=thin;c.keep=keep;c.ground=ground;c.depth=depth;c.here=here;c.patch=patchId;
 return true;
}
)" R"(
// Stage 2: the habitat of a candidate.
bool gcHabitatOf(GcCandidate c,out GcSurvivor o){
 o=(GcSurvivor)0;
 const uint ri=c.rule;const GcRule rule=gcRules[ri];
 uint seed=c.seed;const float2 p=c.p;const float ground=c.ground,depth=c.depth;const uint here=c.here;
 const float2 mapSize=gcMapMetres();
#if GC_F_CLUSTER
 const uint cluster=(uint)rule.cluster;
#else
 const uint cluster=0;
#endif
 const bool underwater=((rule.areas>>kGcWater)&1u)!=0;
 const int2 tile=int2(floor(p*.5));
 const uint baseType=gcBaseTypeAt(tile);
 // Terrain 2.0 land cover: the bare-ground rules below apply to the bare
 // class's part of this rule's share (2.0 decides where ground is bare).
 const bool t2=gcT2On()&&!underwater;
 float t2Bare=0;
 if(t2&&(rule.areas&1u)!=0){const float all=gcT2Coverage(rule.areas,p);t2Bare=all>0?saturate(gcT2Coverage(1u,p)/all):0;}
 if((rule.flags&16u)!=0&&baseType!=2&&baseType!=4&&baseType!=7&&baseType!=15)return false;
 // Dead bushes belong to soil/field/drygrass, never grass, sand, paving or rock.
 if(rule.mesh==10u&&baseType!=1u&&baseType!=5u&&baseType!=11u)return false;
 // Bare dirt/roads grow only a little grass, predominantly along meadow
 // edges. The same world-space coverage field serves active and neighbour maps.
#if GC_F_EDGE
 if(rule.mesh==0u&&(t2?(rule.areas&1u)!=0:here==0u)){
  // The meadow edge is read through a ~2 m world-space warp (low frequency,
  // so a family boundary never lines the tufts up in a row) and the
  // acceptance is scaled by a clump field averaging about 1, so edge tufts
  // gather in irregular clumps at about the same overall amount (save1130:
  // a straight row along zone2's grass/stone tile families).
  const float2 wq=p+gcOrigin.xy;
  float3 edgeNoise=0; // the two warp fields and the clump field, one inlined fbm
  [loop]for(uint f=0;f<3;++f){
   const float v=gcFbm(f==0?wq*.22:f==1?wq*.22+float2(17.3,-9.1):wq*.55,f==0?0x7a11u:f==1?0x51d3u:0x3c6eu);
   if(f==0)edgeNoise.x=v;else if(f==1)edgeNoise.y=v;else edgeNoise.z=v;
  }
  const float2 warp=(edgeNoise.xy-.5)*4;
  const float clumps=2*smoothstep(.35,.65,edgeNoise.z);
  float edge=t2?gcT2Coverage(1u<<1u,p+warp):gcCoverage(1u<<1u,p+warp,false,false);
  const float kept=.01+.99*saturate(edge*clumps);
  if(gcRand(seed)>(t2?lerp(1,kept,t2Bare):kept))return false;
 }else
#endif
 if((rule.flags&1u)!=0&&!underwater){
  const float kept=baseType==2||baseType==4||baseType==15?.08:(baseType==7?.3:1);
  if(gcRand(seed)>(t2?lerp(1,kept,t2Bare):kept))return false;
 }
 // Grass/road transition tiles keep a grassy ETERRTYPE: meadow and dry
 // grass and flowers thin toward their soil/paving corners. The terrain
 // blend shows the road from about share .5, so cover is mostly gone there
 // (the noisy band ends by .55-.65) and the grassy side below ~.35 keeps it
 // all. A soft band, not a cut at .5: the share is bilinear per tile, so a
 // hard threshold would draw straight tile-aligned edges. Grass keeps the
 // sparse road-side tufts of fully bare tiles (3%); flowers keep none.
#if GC_F_EDGE
 if(!t2&&(rule.mesh==0u||cluster==1u)&&(here==1u||here==2u)){ // 2.0: its classes already blend
  const float bare=gcBareShare(p);
  if(bare>0){
   const float road=smoothstep(.35,.55,bare+.2*(gcFbm(p*.7,0x5eed1u)-.5));
   if(gcRand(seed)>lerp(1,cluster==1u?0.0:.03,road))return false;
  }
 }
#endif
 const float4 fields=gcFieldsAt(p);
 const float shore=fields.r*8,swamp=fields.b*8;
 const bool sea=fields.g>.5;
 float accept=1;
 if(rule.field==1)accept=swamp<.05?0:smoothstep(rule.fieldB,rule.fieldB*.35,swamp);
 else if(rule.field==2||rule.field==3){
  float edge=shore;bool outside=false;
#if GC_F_BEACH
  if((rule.flags&32u)!=0){ // shore kelp: irregular clumps, each nearer or farther from the water
   const float4 ks=gcKelpShape();const GcPatch kp=gcPatchAt(p,ks.x,ks.yz,0x4b1d0e57u);
   const float2 d=p-kp.centre;const float a=atan2(d.y,d.x);
   const float lump=1+kGcPatchLump*(.6*sin(2*a+(kp.id&255u)*.0246)+.4*sin(3*a+((kp.id>>8)&255u)*.0246));
   outside=kp.chance>=ks.w||length(d)>kp.radius*lump;
   edge-=(((kp.id>>16)&255u)/255.0*2-1)+(gcRand(seed)-.5);
  }
#endif
  if((rule.field==2)!=sea||shore>=6||outside)accept=0;
  else accept=rule.fieldA>0?smoothstep(rule.fieldA*.4,rule.fieldA,edge)*smoothstep(rule.fieldB,rule.fieldB*.75,edge)
                           :smoothstep(rule.fieldB,rule.fieldB*.3,edge);
 }else if(rule.field==4)accept=sea?smoothstep(rule.fieldA,rule.fieldA+1,depth)*smoothstep(rule.fieldB,rule.fieldB-2,depth):0;
 float4 wall=0;
 if(rule.field==5)accept=smoothstep(rule.fieldB,rule.fieldB*.35,fields.a*8);
#if GC_F_WALL
 else if(rule.field==6){
  float3 art=gcColor.SampleLevel(gcClamp,p/mapSize,0).rgb;
  // Neutral stone/dirt art is not evidence of a dry cave. Wall pockets
  // support moss and understory even away from open water; darker art
  // strengthens that habitat without making the whole floor uniformly lush.
  wall=gcCaveWall(p);
  float wet=max(smoothstep(rule.fieldB,rule.fieldB*.3,shore),smoothstep(rule.fieldB,rule.fieldB*.3,swamp));
  float dark=1-saturate(dot(art,float3(.2126,.7152,.0722)));
  float pocket=smoothstep(rule.fieldB,rule.fieldB*.3,wall.x)*(.35+.65*dark);
  float damp=max(max(wet,pocket),saturate((art.g-max(art.r,art.b))*8));
  accept=fields.a*8<2?0:damp;
 }else if(rule.field==7||rule.field==9){
  wall=gcCaveWall(p);accept=smoothstep(rule.fieldB,rule.fieldB*.3,wall.x);
  if(wall.x<rule.fieldA)accept=0;
  if(rule.field==9)accept*=wall.w;
 }
#endif
 else if(rule.field==8)accept=gcTreesMap.SampleLevel(gcClamp,p/mapSize,0).a;
 if(rule.field!=0&&(accept<=0||gcRand(seed)>=accept))return false;
 if(rule.clumpHi>rule.clumpLo&&gcRand(seed)>smoothstep(rule.clumpLo,rule.clumpHi,gcFbm(p*rule.clumpFreq,ri*131u+7u)))return false;
 const float3 treeKinds=gcTreeInfluence(p);
 const float trees=saturate(treeKinds.r+treeKinds.g);
 const float litter=rule.nearTrees<0?treeKinds.g:(rule.nearTrees==1?treeKinds.r:
  (rule.nearTrees==3?treeKinds.b:saturate(treeKinds.b+treeKinds.g)));
 if(rule.nearTrees!=0&&(litter<=0||gcRand(seed)>=litter))return false;
 float2 slopeDelta=0;
 [loop]for(uint axis=0;axis<2;++axis){
  const float2 d=axis==0?float2(.5,0):float2(0,.5);const float h=gcHeight(gcGround,p-d)-gcHeight(gcGround,p+d);
  if(axis==0)slopeDelta.x=h;else slopeDelta.y=h;
 }
 const float3 n=normalize(float3(slopeDelta,1));
 const bool tuft=(rule.flags&1u)!=0;
 if(tuft&&n.z<.75)return false;
 // Beach wrack (kelp, shells, conches): gentle ground near the water level,
 // never cliffs or banks above the sea.
#if GC_F_BEACH
 if(rule.field==2&&(n.z<kGcKelpSlopeCos||gcAboveWater(p,ground,shore)>kGcKelpAboveWater))return false;
#endif
 const float canopy=saturate(trees*1.2-.35);
 if((rule.mesh==0||rule.mesh==1)&&gcRand(seed)<.8*canopy)return false;
 if(tuft&&rule.field==0&&sea&&gcRand(seed)<smoothstep(3,.8,shore))return false; // beaches stay bare at the waterline
#if GC_F_PILE
 if((rule.flags&2u)!=0){
  if(n.z<.85)return false;
  // Snow piles on snow (never ice or snowy-looking stone art); sand piles on sand.
  if((rule.flags&64u)!=0?gcSoftSandShare(p)<.999:(baseType!=9&&baseType!=12))return false;
 }
#endif
 const float4 painted=gcColor.SampleLevel(gcClamp,p/mapSize,1);
 if(painted.a<.5)return false; // atlas not loaded yet: visibly absent, never a guessed colour
 // Some soil transition tiles carry green grass art despite their soil type.
 if(rule.mesh==10u&&painted.g>painted.r*1.15&&painted.g>painted.b*1.25)return false;
 o.p=p;o.seed=seed;o.rule=ri;o.thin=c.thin;o.keep=c.keep;o.ground=ground;o.depth=depth;o.here=here;o.patch=c.patch;
 o.canopy=canopy;o.swamp=swamp;o.n=n;o.terrain=painted.rgb;o.wall=wall.yz;
 return true;
}

)" R"(
// GC_BUILD_TRAILS 0: neither unit tracks nor snow trails this pass.
#ifndef GC_BUILD_TRAILS
#define GC_BUILD_TRAILS 1
#endif
// Pool overflow (the demand readback grows the pool a few frames later)
// thins a stable subset in the distance thinning's own order instead of
// dropping whatever the GPU appends last, which differs every frame and
// flickered. Instances near the cut shrink out and grow back in.
void gcAppendInstance(uint mesh,GcInstance o,uint4 shade,float order){
 const uint state=gcPass.x+mesh*8;
 gcOverflow.InterlockedAdd(state,1);
 const float kept=1-asfloat(gcOverflow.Load(state+4));
 if(order>=kept)return;
 o.root.w*=smoothstep(order,min(order+.12,1.0),kept);
 uint index;gcArgs.InterlockedAdd(mesh*20+4,1,index);
 if(index<gcCapacity[mesh>>2][mesh&3]){gcInstanceOut[gcBase[mesh>>2][mesh&3]+index]=o;gcShadeInput[gcBase[mesh>>2][mesh&3]+index]=shade;}
}
#ifdef GC_HOSTED_CS
// Hosted plants (a reported issue 3c, hosted_plants.h HostedPlantGpu): one record
// per host object, appended to its mesh pool while in view and nearer than
// the cover limit (no LOD band: it stays as long as its host, a reported issue). The
// instance is the host's frame: tilt (align 1), yaw, scale and stretch; own
// colour mixed fully, no contact, no sway (the meshes carry no bend).
struct GcHosted{float4 root;float4 frame;float3 up;uint indexBase;float4 bounds;uint4 info;uint4 vertexDelta;uint4 tier;};
StructuredBuffer<GcHosted> gcHosted:register(t65);
[numthreads(64,1,1)]void gcHostedCS(uint3 id:SV_DispatchThreadID){
 uint count,stride;gcHosted.GetDimensions(count,stride);
 if(id.x>=count)return;
 const GcHosted h=gcHosted[id.x];
 const float d=max(length(h.bounds.xyz-gcEye.xyz)-h.bounds.w,0);
 // It ends with its host: at the cover limit or where the camera pass culls
 // the host (gcFogControl.z: the draw distance or full fog, whichever is
 // nearer; 0 when no fog frame ran), never in clear view.
 const float far=gcFogControl.z>0?min(gcView.x,gcFogControl.z):gcView.x;
 if(d>=far||gcOutside(h.bounds.xyz,h.bounds.w))return;
 // Green vines (vertexDelta.y): only where green ground is near, never out of
 // sand (user 2026-11-15): grass tiles in the 5x5 tiles (10 m) round the host.
 if(h.vertexDelta.y!=0u){
  const int2 t=int2(floor((h.root.xy-gcOrigin.xy)*.5));uint grass=0;
  [loop]for(int gy=-2;gy<=2;++gy)[loop]for(int gx=-2;gx<=2;++gx)grass+=gcAreaAt(t+int2(gx,gy))==1u?1u:0u;
  if(grass<4u)return;
 }
 GcInstance o;
 o.root=h.root;
 o.shape=uint4(gcPack2(h.frame.x,h.frame.y),gcPack2(h.frame.z,h.frame.w),gcPack2(h.up.x,h.up.y),0u);
 o.color=uint4(gcPackColor(float4(1,1,1,0)),gcPackColor(float4(1,1,1,1)),h.indexBase,0u);
 o.shape.w=h.vertexDelta.x; // GC_HOSTED_VS: a rebound placement's own vertices
 o.extra=uint4(asuint(h.root.z),0u,9u|(15u<<8)|(1u<<17),h.info.y); // mat_plant, align 1, hard surface class
 const float2 slope=-h.up.xy/max(h.up.z,.2);
 const uint4 shade=uint4(asuint(h.bounds.z),asuint(slope.x),asuint(slope.y),gcHash(h.info.y^0x9e3779b9u));
 // LOD tiers (build_hosted_upload): the coarsest level whose
 // deviation projects within the pixel limit (gcFogControl.w: lod_pixel_error,
 // 0 with static LOD off), the next coarser one dithered in while its own
 // projects between the limit and twice it, as the static objects do
 // (nativeStaticLodSelect): stateless and continuous with distance, no pop.
 // A negative gcFogControl.w forces tier -w-1 (hosted_lod, diagnostic). Each
 // tier's vertices lift by its deviation (color.w, mesh units: GC_HOSTED_VS)
 // so a reduced card layer never sinks into its host.
 const uint base[3]={h.indexBase,h.tier.x,h.tier.y},mesh[3]={h.info.x,h.info.z,h.info.w};
 const float error[3]={0,asfloat(h.tier.z),asfloat(h.tier.w)};
 const float pixels=length(gcClip[1].xyz)/length(gcClip[3].xyz)*.5*gcGrid.w*h.root.w/max(length(h.bounds.xyz-gcEye.xyz),1e-3); // per mesh unit
 uint tier=0,next=0;float share=0;
 if(gcFogControl.w<0){
  const uint forced=uint(-gcFogControl.w)-1u;
  tier=forced>=2u&&base[2]!=0u?2u:forced>=1u&&base[1]!=0u?1u:0u;
 }else if(gcFogControl.w>0){
  const float limit=gcFogControl.w;
  [unroll]for(uint t=1;t<3;++t)if(base[t]!=0u&&error[t]*pixels<=limit)tier=t;
  [unroll]for(uint n=2;n>tier;--n)if(base[n]!=0u)next=n; // the nearest coarser level
  if(next!=0u)share=saturate((2*limit-error[next]*pixels)/limit);
 }
 // A level draws as its chunks (vertexDelta.zw: chunks a level), one
 // instance each, so its pool's run is a chunk, not its kind's largest model.
 const uint chunks[3]={h.vertexDelta.z,h.vertexDelta.w&0xffffu,h.vertexDelta.w>>16};
 if(share>0&&share<1){
  // Crossfade: the finer level keeps the dither values below the cut, the
  // coarser the rest (gcCoverClip), so each pixel shows exactly one of them.
  const uint cut=uint(round((1-share)*255));
  GcInstance nearSide=o;nearSide.color.w=tier!=0u?asuint(error[tier]):0u;nearSide.extra.z|=kGcFadeOn|(cut<<20);
  [loop]for(uint k=0;k<chunks[tier];++k){nearSide.color.z=base[tier]+k*3072u;gcAppendInstance(mesh[tier],nearSide,shade,0);}
  tier=next;o.extra.z|=kGcFadeOn|kGcFadeFar|(cut<<20);
 }
 o.color.w=tier!=0u?asuint(error[tier]):0u;
 [loop]for(uint k=0;k<chunks[tier];++k){o.color.z=base[tier]+k*3072u;gcAppendInstance(mesh[tier],o,shade,0);}
}
#endif
// The material class an element takes (S3 terrain roughness index,
// nativeMaterialTerrainRough: 0 ground, 1 hard, 2 grass, 3 snow, 5 sand,
// 6 mud): that of the ground it stands on (its cover area class: bare
// ground, grass, dry grass, sand, snow, swamp, water's edge, lava); stones,
// slabs, shells, bones and crystals are rock (hard). Instance extra.z bits 17-19.
uint gcSurfaceClass(uint area,uint mesh){
 if(mesh<32u&&((0x3b00c00cu>>mesh)&1u)!=0)return 1u; // pebble, stone, shell, conch, slab, bones, crystal, shard, skull
 return (0x16635220u>>((area&7u)*4u))&7u;
}
// Stage 3: the instance of a survivor, appended to its mesh pool.
void gcBuildOf(GcSurvivor c){
 const uint ri=c.rule;const GcRule rule=gcRules[ri];
 uint seed=c.seed;const float2 p=c.p;const float ground=c.ground,depth=c.depth,thin=c.thin,keep=c.keep;
 const uint here=c.here,patchId=c.patch;const float canopy=c.canopy,swamp=c.swamp;const float3 n=c.n,terrain=c.terrain;
#if GC_F_CLUSTER
 const uint cluster=(uint)rule.cluster;
#else
 const uint cluster=0;
#endif
 const bool tuft=(rule.flags&1u)!=0;
 uint mesh=rule.mesh;
 float s=lerp(rule.scaleMin,rule.scaleMax,gcRand(seed));
 float yaw=gcRand(seed)*6.2831853;
#if GC_F_DESERT
 const bool desert=(rule.flags&128u)!=0;
 // A clump's plants by age: the first (central) ones older and larger, the
 // edge ones younger, each its own: from 0.6 of the species' smallest grown
 // size to 1.12 of its largest. thin: the plant's order in its clump.
 if(desert)s=lerp(rule.scaleMin*.6,rule.scaleMax*1.12,saturate(1-.8*sqrt(thin)+(gcRand(seed)-.5)*.7));
#else
 const bool desert=false;
#endif
#if GC_F_WALL
 if(rule.mesh==22u)yaw=atan2(c.wall.y,c.wall.x);
#endif
 if(mesh==8u)s=lerp(.25,.45,gcRand(seed));
#if GC_F_BEACH
 if((rule.flags&4u)!=0){ // wrack lies along the shoreline
  float gx=gcFieldsAt(p+float2(.5,0)).r-gcFieldsAt(p-float2(.5,0)).r,gy=gcFieldsAt(p+float2(0,.5)).r-gcFieldsAt(p-float2(0,.5)).r;
  yaw=atan2(gy,gx)+1.5708+(gcRand(seed)-.5)*.7;
 }
#endif
 float szs=lerp(rule.szMin,rule.szMax,gcRand(seed));
 float sink=rule.sink*s*szs*.4;
 // Thinned survivors grow (the far LOD clumps stay readable); instances near
 // their threshold grow in and shrink out instead of popping.
 // Growth never passes grow_max.
 const float eyeDistance=length(float3(p,ground)+gcOrigin.xyz-gcEye.xyz);
 s*=min(rsqrt(max(keep,.01)),rule.growMax)*gcThinGrow(rule,thin,eyeDistance);
 float farFade=gcFarPixelFade(rule,thin,eyeDistance);
 // Large Suslanger plants past the cover limit dither out over the last
 // fifth of their reach (in full fog there), never a pop (user 2026-11-20).
#if GC_F_DESERT
 if(gcFarThin.z>gcView.x&&(rule.flags&128u)!=0&&rule.lodNear>=70)
  farFade=min(farFade,1-smoothstep(.8*gcFarThin.z,gcFarThin.z,eyeDistance));
#endif
 if(farFade<=0)return;
 if((rule.flags&8u)!=0)s=min(s,.85*depth/szs); // stays below the water surface
 if(rule.bury>0)sink=s*szs*(rule.bury-.2*gcRand(seed)); // of the drawn (grown) height: tips above snow
 // Far meshes of the dense and tall tufts, by thinning and root leaf width on
 // screen; inside the crossfade band both meshes (gcTuftFarWeight).
 uint farMesh=mesh;float farShare=0;
#if GC_F_FAR
 {
  farMesh=mesh==GC_MESH_BLADES?kGcBladesFar:mesh==GC_MESH_FLOWER?GC_MESH_FLOWER_FAR:mesh==GC_MESH_REED?GC_MESH_REED_FAR:
          mesh==GC_MESH_CATTAIL?GC_MESH_CATTAIL_FAR:mesh==GC_MESH_SEAGRASS?GC_MESH_SEAGRASS_FAR:mesh;
  const float leafWidth=mesh==GC_MESH_BLADES?.12:mesh==GC_MESH_FLOWER?.1:mesh==GC_MESH_SEAGRASS?.065:.06;
  if(farMesh!=mesh)farShare=gcOrigin.w>0?1:gcTuftFarWeight(keep,gcTuftPixels(gcClip,float3(p,ground)+gcOrigin.xyz,s,gcGrid.w)*leafWidth,
                                                             (gcHash(seed^0x5bd1e995u)&0xffffu)/65535.0);
  if(farShare>=1)mesh=farMesh;
 }
#endif
 const float j=1+(gcRand(seed)*2-1)*rule.jitter;
 float3 own=rule.own;
 if(desert)own*=lerp(.86,1.08,gcRand(seed)); // each clump plant a little lighter or darker
 const uint palette=(uint)rule.palette;
 if(false){}
#if GC_F_PAL1
 else if(palette==1){
  if(cluster!=0){ // one species per patch, or a second mixed in
   const uint a=patchId%4u,b=(a+1u+(patchId>>4)%3u)%4u;
   own=gcFlowerColor(gcRand(seed)<(((patchId>>6)&1u)!=0?.35:0)?b:a);
  }else own=gcFlowerColor(uint(gcFbm(p*.2,99u)*7)%4);
 }
#endif
#if GC_F_PAL23
 else if(palette==2&&mesh!=8u){
  const bool yellow=terrain.r>.85*terrain.g&&terrain.g>1.5*terrain.b&&terrain.r+terrain.g>.55;
  const uint dryIndex=uint(gcRand(seed)*3)%3,treeIndex=uint(gcRand(seed)*5)%5;
  own=(here==kGcDry||here==kGcSand||yellow)?gcDryLeafColor(dryIndex):gcTreeLeafColor(treeIndex);
 }else if(palette==3){float g=lerp(.85,1.15,gcRand(seed));own=float3(g,g*lerp(.97,1.02,gcRand(seed)),g*lerp(.93,1.03,gcRand(seed)));}
#endif
 if(mesh==8u)own=1;
 float3 tt=rule.tint*j;
 { // low-frequency drift, darker/olive under canopies and around swamps
  float2 driftNoise=0;
  [loop]for(uint f=0;f<2;++f){const float v=gcFbm(f==0?p*.12:p*.09,f==0?55u:77u);if(f==0)driftNoise.x=v;else driftNoise.y=v;}
  float drift=.88+.24*driftNoise.x,hue=(driftNoise.y-.5)*.24;
  tt*=float3(drift*(1+hue)*(1-.28*canopy),drift*(1-.2*canopy),drift*(1-hue)*(1-.32*canopy));
  if(tuft&&swamp>.05){float e=smoothstep(3.5,.5,swamp);tt*=float3(1-.2*e,1-.12*e,1-.4*e);}
 }
 const float sxs=lerp(rule.sxMin,rule.sxMax,gcRand(seed));
#if GC_F_PILE
 if((rule.flags&2u)!=0){
  bool allSnow=true;float radius=s*max(sxs,1)*1.18;
  [loop]for(uint q=0;q<8;++q){
   uint type=gcBaseTypeAt(int2(floor((p+radius*float2(cos(q*.78539816),sin(q*.78539816)))*.5)));
   float2 q2=p+radius*float2(cos(q*.78539816),sin(q*.78539816));
   allSnow=allSnow&&((rule.flags&64u)!=0?gcSoftSandShare(q2)>=.999:(type==9||type==12));
  }
  if(!allSnow)return;
 }
 if(mesh==13u)sink=gcSnowBurial(gcGround,p,s*max(sxs,1)*1.18,s*szs);
#endif
 const float z=ground-sink;
 if(gcOutside(float3(p,z+.5*s*szs)+gcOrigin.xyz,s*max(sxs,1)+.3))return;
 // Live bodies part the blades around them.
 float2 push=0;float flatten=0;
#if GC_F_TRAIL&&GC_BUILD_TRAILS
 // Suslanger bushes and drinn grass lean slightly away from passing units,
 // never laid flat (user 2026-11-20); the succulents carry no authored bend
 // (desert_plants_mesh.h), so they stay rigid.
 const bool desertLean=GC_F_DESERT&&(rule.flags&128u)!=0&&!tuft;
 if(tuft||rule.mesh==10u||desertLean){
  // Visible game tracks and visible live bodies share the recovering mask.
  const float pressed=gcTrailCoverage(p+gcOrigin.xy);
  // Snow trails lay tufts down along the trough, away from its centre line.
  const float2 snowRaw=snowTrailRaw(gcSnowTrail,gcSnowWindow,gcSnowTiles,p+gcOrigin.xy);
  if(snowRaw.x>0){
   const float packed=snowTrailCompaction(snowRaw);
   const float2 rise=gcSnowTrailSlope(p+gcOrigin.xy);const float rl=length(rise);
   push+=(rl>1e-4?rise/rl:float2(cos(yaw),sin(yaw)))*packed;flatten=max(flatten,packed);
  }
  if(pressed>0){
   float2 step=gcView.yz, world=p+gcOrigin.xy;
   float2 gradient=0;
   [loop]for(uint axis=0;axis<2;++axis){
    const float2 d=axis==0?float2(step.x,0):float2(0,step.y);const float g=gcTrailCoverage(world+d)-gcTrailCoverage(world-d);
    if(axis==0)gradient.x=g;else gradient.y=g;
   }
   float l=length(gradient);
   float2 away=l>1e-4?-gradient/l:float2(cos(yaw),sin(yaw));
   push+=away*pressed;flatten=max(flatten,pressed);
  }
  float l=length(push);if(l>1)push/=l;
  if(desertLean){push*=.4;flatten=0;}
 }
#endif
 float blend=rule.blendHeight*s*szs,contact=rule.contact,normalBlend=rule.normalBlend;
 if(mesh==8u){blend=.03*s;contact=.35;}
 if(mesh==13u)blend=.08*s*szs*1.6;
 GcInstance o;
 o.root=float4(float3(p,z)+gcOrigin.xyz,s); // world
 o.shape=uint4(gcPack2(cos(yaw),sin(yaw)),gcPack2(sxs,szs),gcPack2(n.x,n.y),gcPack2(push.x,push.y));
 // Tuft bases take the ground colour at the root, once per instance (the
 // colour map's 0.5 m texels do not vary across a tuft) instead of per blade vertex.
 o.color=uint4(gcPackColor(float4(terrain*tt,flatten)),gcPackColor(float4(own*j,rule.ownMix)),
  tuft?gcPackColor(float4(gcTerrainColor(p,0),1)):0u,0);
 // Sun shadow at the tuft's mid height (gap and soft visibility) follows
 // in gcShadeCS from the exact values held here.
 const float3 shadeAt=float3(p,z+.5*s*szs)+gcOrigin.xyz;const float2 shadeSlope=-n.xy/max(n.z,.2);
 const uint4 shade=uint4(asuint(shadeAt.z),asuint(shadeSlope),gcHash(seed^0x9e3779b9u));
 o.extra=uint4(asuint(ground+gcOrigin.z),gcPack2(blend,contact),
  (uint(rule.material)&15u)|(uint(saturate(rule.frost)*15+.5)<<4)|(uint(saturate(rule.align)*15+.5)<<8)|(uint(saturate(normalBlend)*15+.5)<<12)|(tuft?0x10000u:0u)|
  (gcSurfaceClass(here,rule.mesh)<<17)|((rule.flags&512u)!=0?0x40000000u:0u), // bit 30: chars in the fire (rf_chars)
  gcHash(seed));
 const float order=thin/max(keep,1e-6);
 // The screen-size floor's fade-out: a dither (gcCoverClip's near side); a
 // tuft inside its near/far crossfade shrinks out instead (rare: the floor
 // acts far beyond the crossfade).
 if(farFade<1){
  if(farShare>0&&farShare<1)o.root.w*=farFade;
  else o.extra.z|=kGcFadeOn|(uint(round(farFade*255))<<20);
 }
 if(farShare>0&&farShare<1){
  // Crossfade: the near mesh keeps the dither values below the cut, the far
  // mesh the rest (gcCoverClip), so each pixel shows exactly one of them.
  const uint cut=uint(round((1-farShare)*255));
  GcInstance nearSide=o;nearSide.extra.z|=kGcFadeOn|(cut<<20);
  gcAppendInstance(mesh,nearSide,shade,order);
  o.extra.z|=kGcFadeOn|kGcFadeFar|(cut<<20);
  mesh=farMesh;
 }
 gcAppendInstance(mesh,o,shade,order);
}

)" R"(
// Every window cell once per frame: visible cells join the job list of each
// class with candidate slots there.
[numthreads(64,1,1)]void gcCellsCS(uint3 id:SV_DispatchThreadID){
 const uint width=uint(gcWindow.z),index=id.x;
 if(index>=width*gcStage.w)return; // gcStage.w: window rows
 const int2 cell=int2(gcWindow.xy)+int2(index%width,index/width);
 float near;uint zones;
 if(!gcCellTest(cell,near,zones))return;
#if GC_F_DESERT
 zones=gcCellClump(cell,zones);
#endif
 uint rules,stride;gcRules.GetDimensions(rules,stride);
 // One walk over the rules (the mask read once), slots summed per class.
 const GcRuleMask mask=gcCellMasks.Load(int3(cell,0));
 uint4 low=0;uint2 high=0;
 [loop]for(uint r=0;r<rules;++r){
  if(!gcRuleMasked(mask,r))continue;
  const uint n=gcCellSlots(gcRules[r],near,zones),k=gcRuleClass[r];
  low+=uint4(k==0u?n:0u,k==1u?n:0u,k==2u?n:0u,k==3u?n:0u);high+=uint2(k==4u?n:0u,k==5u?n:0u);
 }
 [loop]for(uint c=0;c<kGcPlaceClasses;++c){
  const uint slots=c==0u?low.x:c==1u?low.y:c==2u?low.z:c==3u?low.w:c==4u?high.x:high.y;
  if(slots==0)continue;
  uint at;gcCellCountOut.InterlockedAdd(c*4,1,at);
  if(at>=gcStage.z)continue; // never: a class holds every window cell
  GcCellJob job;job.cell=uint(cell.x)|(uint(cell.y)<<16);job.near=near;job.zones=zones;job.slots=slots;
  gcCellJobOut[c*gcStage.z+at]=job;
 }
}
// Per class (one group each): the jobs' slot prefix split into rounds of at
// most gcStage.x candidates: a job belongs to the round its first slot falls
// in (gcRound.x apart: the capacity less the largest cell), so a round holds
// at most the split plus one cell. Rounds are contiguous job ranges; each
// gets its dispatch arguments and first job.
groupshared uint gcScanSum[1024];
groupshared uint gcRoundFirst[kGcMaxRounds],gcRoundJobs[kGcMaxRounds];
[numthreads(1024,1,1)]void gcScanCS(uint3 group:SV_GroupID,uint lane:SV_GroupIndex){
 const uint c=group.x,jobs=min(gcCellCounts.Load(c*4),gcStage.z),per=(jobs+1023)/1024,first=lane*per,last=min(first+per,jobs);
 uint sum=0;
 [loop]for(uint j=first;j<last;++j)sum+=gcCellJobs[c*gcStage.z+j].slots;
 gcScanSum[lane]=sum;
 if(lane<kGcMaxRounds){gcRoundFirst[lane]=jobs;gcRoundJobs[lane]=0;}
 GroupMemoryBarrierWithGroupSync();
 // Inclusive prefix of the 1024 partial sums in ten steps, then exclusive.
 [unroll]for(uint step=1;step<1024;step<<=1){
  const uint add=lane>=step?gcScanSum[lane-step]:0u;
  GroupMemoryBarrierWithGroupSync();
  gcScanSum[lane]+=add;
  GroupMemoryBarrierWithGroupSync();
 }
 uint prefix=gcScanSum[lane]-sum,ignored;
 [loop]for(uint j=first;j<last;++j){
  const uint round=min(prefix/gcRound.x,kGcMaxRounds-1); // the renderer keeps the total within the rounds
  InterlockedMin(gcRoundFirst[round],j);InterlockedAdd(gcRoundJobs[round],1,ignored);
  prefix+=gcCellJobs[c*gcStage.z+j].slots;
 }
 GroupMemoryBarrierWithGroupSync();
 if(lane<kGcMaxRounds)gcRoundOut.Store4((c*kGcMaxRounds+lane)*16,uint4(gcRoundJobs[lane],1,1,gcRoundFirst[lane]));
}
[numthreads(64,1,1)]void gcPlaceCS(uint3 group:SV_GroupID,uint lane:SV_GroupIndex){
 const uint jobIndex=gcRounds.Load((gcClassSlot*kGcMaxRounds+gcRunRound)*16+12)+group.x;
 const GcCellJob job=gcCellJobs[gcClassSlot*gcStage.z+jobIndex];
 const int2 cell=int2(job.cell&0xffffu,job.cell>>16);
 const uint ruleCount=gcClassCount;
#if GC_CLASS_RULE_ROWS<=16
 if(lane<ruleCount)gcPrefix[lane+1]=gcCellRuleSlots(cell,gcClassRules[lane>>2][lane&3],job.near,job.zones);
#else
 [loop]for(uint r=lane;r<ruleCount;r+=64)gcPrefix[r+1]=gcCellRuleSlots(cell,gcClassRules[r>>2][r&3],job.near,job.zones); // more rules than lanes
#endif
 GroupMemoryBarrierWithGroupSync();
 if(lane==0){gcPrefix[0]=0;for(uint k=1;k<=ruleCount;++k)gcPrefix[k]+=gcPrefix[k-1];}
 GroupMemoryBarrierWithGroupSync();
 const uint total=gcPrefix[ruleCount];
 [loop]for(uint item=lane;item<total;item+=64){
  uint li=0;[loop]while(li+1<ruleCount&&gcPrefix[li+1]<=item)++li;
  GcCandidate c;
  if(!gcCandidateAt(cell,gcClassRules[li>>2][li&3],item-gcPrefix[li],job.zones,c))continue;
  uint index;
  if(!gcStageAppend(gcStage.x,index))continue;
  gcCandidateOut[index]=c;
 }
}
[numthreads(64,1,1)]void gcHabitatCS(uint3 id:SV_DispatchThreadID){
 if(!gcStageItem(id.x,gcStage.x))return;
 GcSurvivor o;
 if(!gcHabitatOf(gcCandidateIn[id.x],o))return;
 uint index;
 if(!gcStageAppend(gcStage.y,index))return;
 gcSurvivorOut[index]=o;
}
[numthreads(64,1,1)]void gcBuildCS(uint3 id:SV_DispatchThreadID){
 if(!gcStageItem(id.x,gcStage.y))return;
 gcBuildOf(gcSurvivorIn[id.x]);
}
// A neighbour map's cells and stage 1 in one dispatch (GC_PLACE_NEIGHBOUR:
// every rule, no trails): per window cell its test, then every rule's slots.
// Its habitat and build stages are the all-rules programs; neighbours' few
// far-mesh candidates do not pay for classes and rounds.
[numthreads(64,1,1)]void gcNeighbourCS(uint3 group:SV_GroupID,uint lane:SV_GroupIndex){
 const int2 cell=int2(gcWindow.xy)+int2(group.xy);
 if(lane==0){float near;uint zones;gcCellVisible=gcCellTest(cell,near,zones)?1u:0u;gcCellNear=near;
#if GC_F_DESERT
 gcCellZones=gcCellVisible!=0?gcCellClump(cell,zones):0u;
#else
 gcCellZones=zones;
#endif
 }
 GroupMemoryBarrierWithGroupSync();
 if(gcCellVisible==0)return;
 uint rules,stride;gcRules.GetDimensions(rules,stride);
#if GC_RULE_WORDS<=2
 if(lane<rules)gcPrefix[lane+1]=gcCellRuleSlots(cell,lane,gcCellNear,gcCellZones);
#else
 [loop]for(uint r=lane;r<rules;r+=64)gcPrefix[r+1]=gcCellRuleSlots(cell,r,gcCellNear,gcCellZones); // more rules than lanes
#endif
 GroupMemoryBarrierWithGroupSync();
 if(lane==0){gcPrefix[0]=0;for(uint k=1;k<=rules;++k)gcPrefix[k]+=gcPrefix[k-1];}
 GroupMemoryBarrierWithGroupSync();
 const uint total=gcPrefix[rules];
 [loop]for(uint item=lane;item<total;item+=64){
  uint ri=0;[loop]while(ri+1<rules&&gcPrefix[ri+1]<=item)++ri;
  GcCandidate c;
  if(!gcCandidateAt(cell,ri,item-gcPrefix[ri],gcCellZones,c))continue;
  uint index;
  if(!gcStageAppend(gcStage.x,index))continue;
  gcCandidateOut[index]=c;
 }
}

)" R"(
// Pool demand for the readback (the largest of the frame's placement passes,
// active map and neighbours; cleared once per frame); draws use the count
// clamped to the pool. The next frame's keep fraction for this pass keeps
// the demand within 80% of the pool, rising slowly once it fits again.
// The pass's placed instances for the per-instance passes (gcShadeCS,
// gcPrepCS): their dispatch arguments (groups, 1, 1), the total, and per
// mesh the first instance index (exclusive prefix of the clamped counts).
// They walk only placed instances, never the whole pool.
RWByteAddressBuffer gcWorkOut:register(u3);
ByteAddressBuffer gcWork:register(t55);
groupshared uint gcWorkCount[64];
[numthreads(64,1,1)]void gcFinalizeCS(uint lane:SV_GroupIndex){
 uint placed=0;
 if(lane<uint(gcGrid.z)){
  const uint capacity=gcCapacity[lane>>2][lane&3],state=gcPass.x+lane*8;
  uint count=gcArgs.Load(lane*20+4),demand=gcOverflow.Load(state),before;
  gcOverflow.Store(state,0);
  // Thin to 80% of the pool: a demand jump of up to a quarter in one frame
  // (a pan revealing denser ground) still fits, so the over-capacity tail
  // below, dropped in GPU append order (different clumps every frame), is
  // not reached while the readback grows the pool.
  const float fit=float(capacity)*.8,target=float(demand)>fit?fit/float(demand):1;
  const float kept=min(target,1-asfloat(gcOverflow.Load(state+4))+kGcOverflowRecover);
  gcOverflow.Store(state+4,asuint(1-saturate(kept)));
  gcCounts.InterlockedMax((gcPass.x/(uint(gcGrid.z)*8)*uint(gcGrid.z)+lane)*4,demand,before); // this pass's word
  placed=min(count,capacity);
  gcArgs.Store(lane*20+4,placed);
 }
 gcWorkCount[lane]=placed;
 GroupMemoryBarrierWithGroupSync();
 if(lane==0){
  uint total=0;
  for(uint m=0;m<uint(gcGrid.z);++m){gcWorkOut.Store(16+m*4,total);total+=gcWorkCount[m];}
  gcWorkOut.Store3(0,uint3((total+63)/64,1,1));gcWorkOut.Store(12,total);
 }
}
// The pool slot of placed instance i (gcFinalizeCS's prefix), or false past the total.
bool gcWorkSlot(uint i,out uint slot){
 slot=0;
 if(i>=gcWork.Load(12))return false;
 uint mesh=0;
 [loop]for(uint m=1;m<uint(gcGrid.z);++m)if(i>=gcWork.Load(16+m*4))mesh=m;
 slot=gcBase[mesh>>2][mesh&3]+i-gcWork.Load(16+mesh*4);
 return true;
}

// The sun casters of a pass, culled per instance once at placement instead
// of per vertex in every close map: each placed instance of a caster mesh
// (gcPass.y/z: the mesh mask of the ground_cover_shadows level) joins the
// list of every enabled close map it lies in (its reach and a tenth of the
// map for the next frame's camera). Map 0 casts it with the near mesh, maps
// 1 and 2 with the far mesh (their draw arguments), and those two leave out
// the instances smaller than a texel and a half of theirs: the shape is
// chosen per map, never per distance, so panning never changes a tuft's
// shadow in a map and the cascade blend hides the change between maps. A
// crossfading tuft's far copy stays out (its near copy casts): one caster
// per tuft and map. Lists: map s at s * gcPass.w (pool slots) + the pass's
// region; arguments per pass, map and mesh.
RWByteAddressBuffer gcCasterArgs:register(u6);
RWStructuredBuffer<uint> gcCasterSlotOut:register(u7);
[numthreads(64,1,1)]void gcCasterListCS(uint3 id:SV_DispatchThreadID){
 uint slot;
 if(!gcWorkSlot(id.x,slot))return;
 uint mesh=0;
 [loop]for(uint m=1;m<uint(gcGrid.z);++m)if(id.x>=gcWork.Load(16+m*4))mesh=m;
 if((((mesh<32u?gcPass.y:gcPass.z)>>(mesh&31u))&1u)==0)return;
 const GcInstance inst=gcInstanceOut[slot];
 if((inst.extra.z&kGcFadeFar)!=0)return;
 const float r=2*inst.root.w+.5;
 [unroll]for(uint s=0;s<3;++s){
  const float4x4 light=shadowLight[s];
  const float4 c=mul(light,float4(inst.root.xyz,1));
  const float2 reach=abs(mul((float3x3)light,float3(r,0,0)).xy)+abs(mul((float3x3)light,float3(0,r,0)).xy)+
                     abs(mul((float3x3)light,float3(0,0,r)).xy);
  if(((shadowControl.x>>s)&1u)==0||any(abs(c.xy)>1.1*c.w+reach))continue;
  if(s>0&&inst.root.w<1.5*shadowBias[s].x)continue;
  // Coarser maps (1, 2): a tuft a few texels across casts as a stable
  // subset, thinned like the main pass's distance thinning: from 1.5 to 12
  // texels a quarter to all of them cast, each survivor grown across by
  // 1/sqrt(kept share) so the covered area stays (the grow level rides in the
  // slot's top 4 bits, gcShadowVS). The subset is a hash of the tuft's
  // position, so it never changes while the tuft stands.
  uint grow=0;
  [branch]if(s>0&&(inst.extra.z&0x10000u)!=0){
   const float keep=lerp(.25,1,saturate((inst.root.w/shadowBias[s].x-1.5)/10.5));
   uint h=asuint(inst.root.x)*0x9E3779B1u^asuint(inst.root.y)*0x85EBCA77u;h^=h>>15;h*=0x2C1B3C6Du;h^=h>>12;
   if((h>>8)*(1.0/16777216.0)>=keep)continue;
   grow=(uint)round(saturate(rsqrt(keep)-1)*15);
  }
  uint index;gcCasterArgs.InterlockedAdd((((gcPass.x/(uint(gcGrid.z)*8))*3+s)*uint(gcGrid.z)+mesh)*20+4,1,index);
  gcCasterSlotOut[s*gcPass.w+gcBase[mesh>>2][mesh&3]+index]=slot|grow<<28;
 }
}
)" R"(
// Occlusion of the placed instances (D3D12 render_ground_cover_d3d12): each
// instance's bound against this frame's terrain pyramid (renderer_occlusion:
// farthest depth per texel, 0 near), which only the terrain wrote so far and
// later draws only bring nearer, so a hidden bound stays hidden: exact.
// The visible instances form each mesh's draw list (gcVisible, the pool's
// layout), drawn through the list's arguments (gcArgs here). Sun casters keep
// every placed instance (gcCasterListCS): a hidden tuft can still cast.
Texture2D<float> gcHiZ:register(t42);
// gcHiZSize: level-0 width, height, levels, 1 while bound. gcCullMesh: per
// mesh (two per row) its farthest vertex from the root in mesh units and its
// largest bend weight; a negative radius: never culled. gcCullControl.x: test
// the terrain pyramid.
cbuffer GcCull:register(b13){float4 gcHiZSize;uint4 gcCullControl;float4 gcCullMesh[GC_CULL_ROWS];};
RWStructuredBuffer<uint> gcVisibleOut:register(u6);
// The sphere (c, r) lies wholly behind the pyramid's farthest depth over its
// screen rectangle (the level where it spans at most 2x2 texels, widened by
// margin level-0 texels); a bound reaching the near plane is never hidden.
bool gcHiZHidden(Texture2D<float> hiz,float4 size,float4x4 clip,float3 c,float r,float margin){
 if(size.w<=0)return false;
 float2 lo=1e30,hi=-1e30;float nearest=1;
 [unroll]for(uint k=0;k<8;++k){
  const float4 q=mul(clip,float4(c+r*float3((k&1)!=0?1:-1,(k&2)!=0?1:-1,(k&4)!=0?1:-1),1));
  if(q.w<=1e-5)return false;
  const float2 ndc=q.xy/q.w;lo=min(lo,ndc);hi=max(hi,ndc);nearest=min(nearest,q.z/q.w);
 }
 if(nearest<=0)return false;
 const float2 p0=max(saturate(float2(lo.x,-hi.y)*.5+.5)*size.xy-margin,0),p1=min(saturate(float2(hi.x,-lo.y)*.5+.5)*size.xy+margin,size.xy);
 const float2 extent=max(p1-p0,1e-4);
 const uint mip=(uint)clamp(ceil(log2(max(extent.x,extent.y))),0.0,size.z-1);
 const float scale=exp2((float)mip);const int2 last=max(int2(size.xy)>>mip,int2(1,1))-1;
 const int2 t0=clamp(int2(p0/scale),int2(0,0),last),t1=clamp(int2(p1/scale),int2(0,0),last);
 const float farthest=max(max(hiz.Load(int3(t0,mip)),hiz.Load(int3(t1.x,t0.y,mip))),
                          max(hiz.Load(int3(t0.x,t1.y,mip)),hiz.Load(int3(t1,mip))));
 return nearest>farthest;
}
[numthreads(64,1,1)]void gcCullCS(uint3 id:SV_DispatchThreadID){
 uint slot;
 if(gcWorkSlot(id.x,slot)){
  uint mesh=0;
  [loop]for(uint m=1;m<uint(gcGrid.z);++m)if(id.x>=gcWork.Load(16+m*4))mesh=m;
  const float4 row=gcCullMesh[mesh>>1];const float2 shape=(mesh&1)!=0?row.zw:row.xy;
  bool hidden=false;
  [branch]if(shape.x>=0&&gcCullControl.x!=0){
   const GcInstance inst=gcInstances[slot];
   const float2 stretch=gcUnpack2(inst.shape.y);
   // gcVertexFrameAt: a vertex lies within |p| * the largest stretch * scale
   // of the root (yaw and the terrain frame keep lengths, pressing keeps the
   // swayed length), the sway adding at most |wind| * force * sway * bend.
   const float sway=abs(gcDrawInputs[slot].extra.y);
   const float r=inst.root.w*(shape.x*max(max(stretch.x,stretch.y),1)+length(gcWind.xy)*abs(gcWind.z)*sway*shape.y)+.02;
   hidden=gcHiZHidden(gcHiZ,gcHiZSize,gcClip,inst.root.xyz,r,0);
  }
  if(!hidden){
   uint index;gcArgs.InterlockedAdd(mesh*20+4,1,index);
   gcVisibleOut[gcBase[mesh>>2][mesh&3]+index]=slot;
  }
 }
}
// Owner culling (D3D12, after the active map's depth prepass): the prepass
// wrote each covered pixel's instance (pool slot + 1, gcDepthPS target 2,
// the last fragment its LESS_EQUAL test kept, which is the one the material
// pass's EQUAL test shades). gcOwnerMarkCS stamps those instances this frame
// (gcOwnerControl.x, never 0); gcOwnerListCS rebuilds each mesh's draw list
// from the stamped ones, in the pool's layout as gcCullCS. An instance that
// owns no pixel draws nothing in the material pass, so leaving it out keeps
// the image and saves its vertex work and rasterization.
cbuffer GcOwner:register(b13){uint4 gcOwnerControl;}; // x stamp, y width, z height
Texture2D<uint> gcOwnerIds:register(t69);
RWStructuredBuffer<uint> gcOwnerFlagOut:register(u7);
StructuredBuffer<uint> gcOwnerFlags:register(t63);
// Four pixels of a row per thread; a run of one instance stamps it once.
[numthreads(8,8,1)]void gcOwnerMarkCS(uint3 id:SV_DispatchThreadID){
 if(id.y>=gcOwnerControl.z)return;
 uint last=0;
 [unroll]for(uint k=0;k<4;++k){
  const uint x=id.x*4+k;
  if(x>=gcOwnerControl.y)break;
  const uint owner=gcOwnerIds.Load(int3(x,id.y,0));
  if(owner!=0&&owner!=last)gcOwnerFlagOut[owner-1]=gcOwnerControl.x;
  last=owner;
 }
}
[numthreads(64,1,1)]void gcOwnerListCS(uint3 id:SV_DispatchThreadID){
 uint slot;
 if(!gcWorkSlot(id.x,slot)||gcOwnerFlags[slot]!=gcOwnerControl.x)return;
 uint mesh=0;
 [loop]for(uint m=1;m<uint(gcGrid.z);++m)if(id.x>=gcWork.Load(16+m*4))mesh=m;
 uint index;gcArgs.InterlockedAdd(mesh*20+4,1,index);
 gcVisibleOut[gcBase[mesh>>2][mesh&3]+index]=slot;
}
// Sun shadow per placed instance (after gcFinalizeCS clamped the counts):
// the blocker gap at the tuft's mid height (contact hardening) and the full
// soft visibility with that gap, from the exact placement values.
[numthreads(64,1,1)]void gcShadeCS(uint3 id:SV_DispatchThreadID){
 uint slot;
 if(!gcWorkSlot(id.x,slot))return;
 const uint4 shade=gcShadeInput[slot];const GcInstance inst=gcInstanceOut[slot];
 const float3 at=float3(inst.root.xy,asfloat(shade.x));const float2 slope=asfloat(shade.yz);
 const uint slice=nativeShadowSlice(at);
 const float gap=gcSunGap(slice,at,slope,shade.w);
 float tuftSun=-1;
 [branch]if(gcTuftShadowShare(gap)>0)tuftSun=gcSunVisibilityIn(slice,at,slope,inst.extra.w,gap,8);
 gcInstanceOut[slot].color.w=f32tof16(gap)|(tuftSun<0?0x1000000u:uint(saturate(tuftSun)*255+.5)<<16);
}
// Per instance and frame, everything the vertex stage used to evaluate per
// vertex from the instance position alone: the fog chain and cloud shadow at
// the tuft's mid height, and the wind sway (exactly the per-vertex value: it
// depends on the root and the instance phase only). GC_PREP_NEIGHBOUR:
// neighbour cover, the neighbour piece fog band.
#ifndef GC_PREP_NEIGHBOUR
#define GC_PREP_NEIGHBOUR 0
#endif
// GC_PREP_FOG 0: the game's fog is off this frame; GC_PREP_CLOUD 0: no cloud
// shadow map (sky clouds off).
#ifndef GC_PREP_FOG
#define GC_PREP_FOG 1
#endif
#ifndef GC_PREP_CLOUD
#define GC_PREP_CLOUD 1
#endif
[numthreads(64,1,1)]void gcPrepCS(uint3 id:SV_DispatchThreadID){
 uint slot;
 if(!gcWorkSlot(id.x,slot))return;
 const GcInstance inst=gcInstanceOut[slot];
 const float3 at=inst.root.xyz+float3(0,0,.5*inst.root.w*gcUnpack2(inst.shape.y).y);
 const float4 clip=mul(gcClip,float4(at,1));
 float4 fog=float4(0,0,0,1);
#if GC_PREP_FOG
 float border=1;
 if(gcFogControl.y!=0&&gcFogControl.x>0){
  // Neighbour cover (gcFogRange holds the piece's raw edges) fogs exactly
  // like its terrain and decorations: its band gives way where pieces adjoin.
#if GC_PREP_NEIGHBOUR
  float density=neighbourPieceFogDensity(at.xy,gcFogRange,gcFogControl.x,gcFogSeam,gcFogCurve,gcFogPieces,uint(gcFogPieceInfo.x));
#else
  float density=borderFogDensity(at.xy,gcFogRange,gcFogControl.x,gcFogSeam,gcFogCurve,gcFogSpanLo,gcFogSpanHi);
#endif
  border=1-floor(density*255)/255;
 }
 // The world's fog chain (atmosphere, border fog, draw-distance fade, in
 // nativePS's order) is affine in the surface colour: run it on black for the
 // added light and keep the product of its transmittances for the colour (and
 // the AO share). The border fog before the atmosphere (the old order) put the
 // haze over border-fogged cover: where the haze is darker than the sky behind
 // (cloud-shadowed air), distant and neighbour-map cover came out darker than
 // the terrain under it (user, cand-1108 zone1 fog).
 fog=float4(0,0,0,1);
 if(gcSwitches.y>0&&clip.w>1e-5){
  float3 ndc=clip.xyz/clip.w;
  float4 position=float4(float2(ndc.x*.5+.5,.5-ndc.y*.5)/fogScreen.xy,ndc.z,clip.w);
  float f=nativeFogFactor(border,position);
  // Caves: the volume's light and the exit glow in the fog, exactly as the
  // native pixel shader tints it (0 elsewhere).
  float3 caveFog=nativeCaveFogLight(at)+nativeCaveExitGlow(at);
  float3 added=0;
  float kept=nativeAtmosphereCoreAt(added,position,saturate(gcFogColor.rgb+caveFog),at);
  added=lerp(saturate(borderFogColorAt(at,gcFogColor.rgb)+caveFog),added,f);
  kept*=f*nativeDrawFadeToAt(added,at,gcFogColor.rgb);
  fog=float4(added,kept);
 }
#endif
 const float phase=(inst.extra.w&0xffffu)*(6.2831853/65536.0);
 #if GC_PREP_CLOUD
 const float cloud=skyCloudVisibility(at);
#else
 const float cloud=1; // skyCloudVisibility without a cloud map
#endif
 // Rain wetness as on the world surfaces: dry under roofs and crowns (the
 // soft shelter map, once per tuft) and while snow lies.
 float wet=0;
 [branch]if(nativeWet.x>0)wet=saturate(nativeWet.x)*gcShelterKeep(at)*(1-saturate(nativeSnowCover.x*3));
 // w: the sway at last frame's clock (gcWind2.w), for the upscaler's motion (gcVS, GC_PIXEL_MOTION).
 GcDrawInput d;d.fog=fog;d.extra=float4(cloud,gcWindSway(inst.root.xy,gcWind.xy,gcEye.w,gcWind.w,gcWind2.x,phase),wet,
                                       gcWindSway(inst.root.xy,gcWind.xy,gcWind2.w,gcWind.w,gcWind2.x,phase));
 gcDrawInputOut[slot]=d;
}
// Terrain colour map: 4 texels per 2 m tile, from each tile's own atlas cell.
[numthreads(8,8,1)]void gcPaintCS(uint3 id:SV_DispatchThreadID){
 uint2 tile=id.xy/gcPaintTexels;
 if(tile.x>=gcPaintTilesX||tile.y>=gcPaintTilesY)return;
 GcTile t=gcTiles[tile.y*gcPaintTilesX+tile.x];
 if(t.material!=gcPaintMaterial)return;
 float2 f=(float2(id.xy%gcPaintTexels)+.5)/gcPaintTexels;
 float3 sum=0;
 [unroll]for(uint b=0;b<4;++b)[unroll]for(uint a=0;a<4;++a){
  float2 g=f+(float2(a,b)+.5)/(4.0*gcPaintTexels)-.5/gcPaintTexels;
  float2 uv=lerp(lerp(t.uv00,t.uv10,g.x),lerp(t.uv01,t.uv11,g.x),g.y);
  sum+=gcAtlas.SampleLevel(gcClamp,uv,0).rgb;
 }
 gcColorOut[id.xy]=float4(sum/16,1);
}
// Per-metre fields: distance to the actual water line (vertices with water over
// the ground) and whether that water is the sea, distance to swamp, snow
// within 2 tiles.
[numthreads(8,8,1)]void gcFieldsCS(uint3 id:SV_DispatchThreadID){
 if(id.x>=uint(gcGrid.x*2)||id.y>=uint(gcGrid.y*2))return;
 float2 p=float2(id.xy)+.5;int2 t=int2(floor(p*.5));
 float shore=8,sea=0,swamp=8,lava=8,nearest=1e9;
 [loop]for(int vy=-6;vy<=7;++vy)[loop]for(int vx=-6;vx<=7;++vx){
  int2 v=int2(id.xy)+int2(vx,vy);
  if(gcVertexDepth(v)<=.05)continue;
  float d=length(float2(v)-p);
  int2 vt=clamp(v/2,int2(0,0),int2(gcGrid.xy)-1);uint liquid=gcAreaAt(vt)&15u;
  if(liquid==kGcSwamp){swamp=min(swamp,max(d-.5,0));continue;}
  if(liquid==7u){lava=min(lava,max(d-.5,0));continue;}
  if(liquid!=kGcWater)continue;
  if(d<nearest){nearest=d;sea=gcSea.Load(int3(vt,0));}
 }
 if(nearest<1e9)shore=max(nearest-.5,0);
 if(gcHeight(gcSurface,p)-gcHeight(gcGround,p)>.05&&(gcAreaAt(t)&15u)==kGcWater)shore=0;
 [loop]for(int y=-4;y<=4;++y)[loop]for(int x=-4;x<=4;++x){
  int2 q=t+int2(x,y);uint v=gcAreaAt(q);if(v==0xffu)continue;
  float2 lo2=float2(q)*2,d2=max(max(lo2-p,p-(lo2+2)),0);
  uint a=v&15u;
  if(a==7u)lava=min(lava,length(d2));
 }
 gcColorOut[id.xy]=float4(shore/8,sea,swamp/8,lava/8);
}

// Upscaler object motion of swaying cover, in the material pass itself (D3D12
// only: FXC never sees EID3D12): cover and strands (not snow piles, which keep
// the camera motion) also write the object motion targets 3 and 4 the active
// map binds beside the world's; elsewhere nothing is bound there and the
// writes are dropped. b13: last frame's unjittered world clip, this frame's
// jitter and the render size (NativeMotionConstants' values).
#if defined(EID3D12) && !(defined(GC_VS_SNOW) && GC_VS_SNOW) && !(defined(GC_PS_KIND) && GC_PS_KIND==3)
#define GC_PIXEL_MOTION 1
#else
#define GC_PIXEL_MOTION 0
#endif
#if GC_PIXEL_MOTION
cbuffer GcMotion:register(b13){row_major float4x4 gcMotionPreviousClip;float4 gcMotionJitter;};
#endif
struct GcOut{float4 p:SV_Position;float3 wp:TEXCOORD0;float3 n:TEXCOORD1;float3 alb:TEXCOORD2;float2 uv:TEXCOORD3;
#if GC_PIXEL_MOTION
 // This vertex last frame (the wind's part of its offset at last frame's sway), last frame's clip.
 float4 motionClip:TEXCOORD20;
#endif
 float frost:TEXCOORD4;float4 gnd:TEXCOORD5;float4 own:TEXCOORD6;nointerpolation uint mat:TEXCOORD7;
 float wrap:TEXCOORD9;nointerpolation float snowHeightScale:TEXCOORD10;float2 groundSlope:TEXCOORD11;
 // Border fog and atmosphere as colour*w+rgb (affine in the surface colour),
 // and the cloud shadow: both vary over metres, evaluated per instance (gcPrepCS).
 nointerpolation float4 fog:TEXCOORD8;nointerpolation float cloud:TEXCOORD12;
 // Rain wetness of the tuft (gcPrepCS).
 nointerpolation float wet:TEXCOORD19;
 // Sun blocker gap (world metres, 0 none) found once per instance at placement.
 nointerpolation float sunGap:TEXCOORD13;
 // Instance hash: the sun filter disk turns once per tuft (and per frame
 // while the history integrates), so a tuft's pixels read the same texels.
 nointerpolation uint shadowSeed:TEXCOORD14;
 // The tuft's contact-hardening sun visibility (placement); -1 none.
 nointerpolation float sunTuft:TEXCOORD15;
 // Near/far crossfade (gcFadeWord); 0 none.
 nointerpolation uint fade:TEXCOORD18;
#ifdef NATIVE_FIRE_BURN
 // Fire burn at the tuft's root (nativeBurnAt, whole tuft): x 0..1 how burnt, y game seconds since the front.
 nointerpolation float2 burn:TEXCOORD21;float burnH:TEXCOORD22; // height over its root (gcBurnCut)
#endif
 // Point lamps and emissive glow at the vertex (cover; the snow pile shades
 // per pixel as terrain).
 float3 lamp:TEXCOORD16;float3 glow:TEXCOORD17;};
// Vertex permutations, chosen per draw: GC_VS_SNOW for the snow pile mesh
// (every one of its rules is snow material), GC_VS_POINT_SHADOWS when a lamp
// has a shadow slot this frame.
#ifndef GC_VS_SNOW
#define GC_VS_SNOW 0
#endif
#ifndef GC_VS_POINT_SHADOWS
#define GC_VS_POINT_SHADOWS 0
#endif
#ifndef GC_SNOW_TRAILS
#define GC_SNOW_TRAILS 1
#endif
// gcGroundNormal (ground_cover_surface.h) with one inlined height read
// (p+(-d) is exactly p-d).
float3 gcGroundNormalLoop(Texture2D<float> t,float2 p){
 float4 h=0;
 [loop]for(uint k=0;k<4;++k){
  const float v=gcHeight(t,p+(k==0?float2(-.5,0):k==1?float2(.5,0):k==2?float2(0,-.5):float2(0,.5)));
  if(k==0)h.x=v;else if(k==1)h.y=v;else if(k==2)h.z=v;else h.w=v;
 }
 return normalize(float3(h.x-h.y,h.z-h.w,1));
}
)" R"(
// The vertex's placement: shared verbatim by the material and depth-only
// vertex programs, its position precise, so both rasterize bit-identical
// depth (the material pass tests EQUAL against the depth prepass).
struct GcVertexFrame{GcVertex v;GcInstance inst;GcDrawInput drawInput;float3 root;float scale;float2 yaw;float2 stretch;
 float3 tn;float3 nn;float3 wp;float4 p;
#ifdef NATIVE_FIRE_BURN
 float2 burn;
#endif
};
// The pixel stage's crossfade word: cut (bits 0-7), far side (8), on (9),
// and the tuft's hash (16-31) offsetting its dither pattern.
uint gcFadeWord(GcInstance inst){
 const uint bits=inst.extra.z;
 return (bits&kGcFadeOn)!=0?((bits>>20)&0x3ffu)|(inst.extra.w&0xffff0000u):0u;
}
#ifdef GC_HOSTED_VS
// Hosted plants (a reported issue 3c): a hosted kind's mesh is a run of identity
// indices (b12 gcDrawPadding.x its first); each instance pulls its model's
// index from the map's hosted indices (color.z: 1 + the model's first, padded
// with degenerate repeats) and the vertex from the map's hosted vertices,
// shifted to a rebound placement's own copy by shape.w.
StructuredBuffer<GcVertex> gcHostedVertices:register(t69);
StructuredBuffer<uint> gcHostedIndices:register(t113);
// Padding past a model's own triangles (kHostedPadIndex, whole triangles):
// the vertex stages emit it outside the clip volume without pulling a vertex.
bool gcHostedPad(uint vertexId,uint slot){return gcHostedIndices[gcInstances[slot].color.z-1u+(vertexId-gcDrawPadding.x)]==0xffffffffu;}
#endif
GcVertexFrame gcVertexFrameAt(uint vertexId,uint slot,bool frozenSway=false){
#ifdef GC_HOSTED_VS
 GcInstance inst=gcInstances[slot];
 GcVertex v=gcHostedVertices[gcHostedIndices[inst.color.z-1u+(vertexId-gcDrawPadding.x)]+inst.shape.w];
 v.p+=v.n*asfloat(inst.color.w); // a reduced tier's lift by its deviation (gcHostedCS; 0 at full detail)
#else
 GcVertex v=gcVertices[vertexId];GcInstance inst=gcInstances[slot];
#endif
 float3 root=inst.root.xyz;float scale=inst.root.w;
 float2 yaw=gcUnpack2(inst.shape.x),stretch=gcUnpack2(inst.shape.y),tn2=gcUnpack2(inst.shape.z),push=gcUnpack2(inst.shape.w);
#ifdef GC_HOSTED_VS
 push=0; // shape.w is the vertex shift here
#endif
 float3 tn=float3(tn2,sqrt(saturate(1-dot(tn2,tn2))));
 float4 tint=gcUnpackColor(inst.color.x),own=gcUnpackColor(inst.color.y);
 float ground=asfloat(inst.extra.x);float2 contact=gcUnpack2(inst.extra.y);uint bits=inst.extra.z;
 uint mat=bits&15u;float frost=((bits>>4)&15u)/15.0,align=((bits>>8)&15u)/15.0,normalBlend=((bits>>12)&15u)/15.0;
 bool tuft=(bits&0x10000u)!=0;
 float3 lp=v.p*float3(stretch.x,1,stretch.y);
 float3 r=float3(lp.x*yaw.x-lp.y*yaw.y,lp.x*yaw.y+lp.y*yaw.x,lp.z);
 float3 rn=float3(v.n.x*yaw.x-v.n.y*yaw.y,v.n.x*yaw.y+v.n.y*yaw.x,v.n.z);
 float3 up=normalize(lerp(float3(0,0,1),tn,align));
 float3 tx=normalize(float3(1,0,0)-up*up.x),ty=cross(up,tx);
 precise float3 offset=(r.x*tx+r.y*ty+r.z*up)*scale;
 float3 nn=normalize(rn.x*tx+rn.y*ty+rn.z*up);
 // Wind (the shared renderer wind): gust bands travelling downwind plus a
 // per-instance flutter; the authored bend weight keeps roots planted.
 const GcDrawInput drawInput=gcDrawInputs[slot];
 float bend=v.ex.y*scale;
 // Frozen (sun maps 1 and 2, where the sway is below a texel): the steady
 // lean of gcWindSway, so those maps keep their cover while the camera
 // stands (owned_shadow_casters_animate).
 offset.xy+=gcWind.xy*bend*gcWind.z*(frozenSway?.32:drawInput.extra.y)*(1-tint.a);
 // Units and current game-visible tracks part/press blades (per instance).
 // The shear alone moved a pressed blade tip 1.6x its height sideways while
 // lowering it 0.9x: a fully pressed blade grew to ~1.6x its length. Keep
 // each vertex at its rest distance from the root, so pressing lays the
 // blade down instead of stretching it.
 const float rest=length(offset);
 offset.xy+=push*bend*1.6;offset.z-=tint.a*bend*.9;
 [branch]if(tint.a>0||any(push!=0)){const float pressed=length(offset);if(pressed>1e-6)offset*=rest/pressed;}
 #ifdef NATIVE_FIRE_BURN
 float2 burnRoot=float2(0,-1);
#if !GC_VS_SNOW
 // Fire burn (nativeBurnAt at the root, for the whole tuft): burnt grass
 // and plants shrink to short stubble as they char (every pass: the
 // prepass, shadows and colour).
 // Every kind that can burn: tufts, plain cover, bark (twigs, logs, cones,
 // roots, dead bushes), mushrooms, strands and wrack, plant cards; stones,
 // slabs, puddles and snow do not (user, cand-1128: every ground-cover kind
 // must burn).
 [branch]if(nativeBurnRow(1).w>0&&(tuft||mat==0u||mat==1u||(mat>=6u&&mat<=9u))){
#ifdef GC_HOSTED_VS
  // The mesh kind comes from the hosted table: 1 dead vines, 2 living
  // attachments. Keep their host-relative shape; shrinking detaches vines
  // and moss shells from the supporting tree or rock.
  if(gcDrawPadding.y==2u){
   burnRoot=nativeBurnAt(root.xy);
   const float2 crown=nativeBurnCrownAt(root.xy);
   if(crown.x>0&&(burnRoot.x<=0||crown.y>burnRoot.y))burnRoot=crown;
   burnRoot.x=-saturate((burnRoot.x-.1)/.8); // chars in place on its host (negative: no dissolve)
  }
#else
  // The ground's own soft edge (nativeBurnAt x 0..1), so the cover chars
  // with the soil under it instead of standing green on black ground. Every
  // kind takes the full burn, on sand too, at full size (user, cand-1128:
  // the shrinking is not cool): it chars from the tip down, then grass,
  // bushes and leafy cover dissolve to a short charred stub (gcBurnCut);
  // deadwood, mushrooms and succulents (rf_chars, bit 30: a negative burn
  // amount) only char (user: shrooms, succulents and deadwood can char).
  const bool chars=(bits&0x40000000u)!=0;
  burnRoot=nativeBurnAt(root.xy);burnRoot.x=saturate((burnRoot.x-.1)/.8);
  if(chars)burnRoot.x=-burnRoot.x;
#endif
 }
#endif
#endif
 // Snow follows the actual height field at every vertex, including the rim;
 // snow trails cut it down to their floor and heap it into their berms.
 if(GC_VS_SNOW){
  offset.xy=r.xy*scale;
  float2 p=root.xy+offset.xy;
#if GC_SNOW_TRAILS
  float2 trail=snowTrailRaw(gcSnowTrail,gcSnowWindow,gcSnowTiles,p);
#else
  float2 trail=0; // snowTrailRaw without a field
#endif
  float pileRise=r.z*scale;
  // A fire melts the pile down smoothly (nativeBurnSnowMelt: in over 1.5 s,
  // back on the refill law): its height over the ground scales away and it
  // sinks just under the ground when fully melted, where the buried test
  // hides it. A dithered cut showed a screen-door crosshatch over a part
  // melt (c8 shot c_15s_yaw45).
  {
   const float melt=nativeBurnSnowMelt(p);
   const float burial=ground-root.z;
   pileRise=burial+(pileRise-burial)*(1-melt)-.03*melt;
  }
  float3 world=gcSnowPosition(gcGround,p-gcOrigin.xy,pileRise,ground-root.z,trail)+gcOrigin.xyz;
  offset=world-root;
  tn=gcGroundNormalLoop(gcGround,world.xy-gcOrigin.xy);
  // Smooth shading normal: the ground slope plus the pile's own analytic
  // slope (mesh normal through its stretch and yaw), giving way to the
  // trail's slope where a trail cuts the pile.
  float2 pile=-v.n.xy/max(v.n.z,.05)*float2(stretch.y/stretch.x,stretch.y);
  pile=float2(pile.x*yaw.x-pile.y*yaw.y,pile.x*yaw.y+pile.y*yaw.x);
  float cut=snowTrailCompaction(trail);
#if GC_SNOW_TRAILS
  float2 slope=-tn.xy/max(tn.z,.05)+(1-cut)*pile+cut*gcSnowTrailSlope(p);
#else
  float2 slope=-tn.xy/max(tn.z,.05)+(1-cut)*pile+cut*float2(0,0);
#endif
  nn=normalize(float3(-slope,1));
 }
 GcVertexFrame f;
#ifdef NATIVE_FIRE_BURN
 f.burn=burnRoot;
#endif
 f.v=v;f.inst=inst;f.drawInput=drawInput;f.root=root;f.scale=scale;f.yaw=yaw;f.stretch=stretch;f.tn=tn;f.nn=nn;
 precise float3 wp=root+offset;precise float4 clip=mul(gcClip,float4(wp,1));
 f.wp=wp;f.p=clip;
 return f;
}
#ifdef EID3D12
// D3D12 draws each mesh's visible list (gcCullCS), in the pool's layout.
StructuredBuffer<uint> gcVisible:register(t68);
uint gcDrawSlot(uint instanceId){return gcVisible[gcDrawBase+instanceId];}
#else
uint gcDrawSlot(uint instanceId){return gcDrawBase+instanceId;}
#endif
GcVertexFrame gcVertexFrame(uint vertexId,uint instanceId){return gcVertexFrameAt(vertexId,gcDrawSlot(instanceId));}
GcOut gcVS(uint vertexId:SV_VertexID,uint instanceId:SV_InstanceID){
#ifdef GC_HOSTED_VS
 [branch]if(gcHostedPad(vertexId,gcDrawSlot(instanceId))){GcOut gone=(GcOut)0;gone.p=float4(0,0,-1,1);return gone;}
#endif
 const GcVertexFrame f=gcVertexFrame(vertexId,instanceId);
 const GcVertex v=f.v;const GcInstance inst=f.inst;const GcDrawInput drawInput=f.drawInput;
 const float3 root=f.root,tn=f.tn,nn=f.nn;const float scale=f.scale;const float2 stretch=f.stretch;
 float4 tint=gcUnpackColor(inst.color.x),own=gcUnpackColor(inst.color.y);
 float ground=asfloat(inst.extra.x);float2 contact=gcUnpack2(inst.extra.y);uint bits=inst.extra.z;
 uint mat=bits&15u;float frost=((bits>>4)&15u)/15.0,normalBlend=((bits>>12)&15u)/15.0;
 bool tuft=(bits&0x10000u)!=0;
 GcOut o;o.snowHeightScale=scale*stretch.y;
 // The terrain gradient under the cover: its sun-shadow receiver plane.
 o.groundSlope=-tn.xy/max(tn.z,.2);
 o.wp=f.wp;o.p=f.p;
 float3 below;
 if(tuft)below=gcUnpackColor(inst.color.z).rgb;else below=gcTerrainColor(o.wp.xy-gcOrigin.xy,0);
 o.alb=lerp(tint.rgb,v.c.rgb*own.rgb,saturate(v.c.a+own.a))*v.ex.x;
 o.wrap=.4;
 if(tuft){
  // Blade bases are the ground they grow from: its painted colour (slightly
  // shaded), its normal and its lighting, fading to the blade over the lower
  // third, so no cut line shows where cover meets terrain.
  float base=1-smoothstep(0,.3,v.p.z);
  // Buried tufts (snow grass): the painted snow rises 5 cm up the blades
  // from the snow line, a little snow banked at the base.
  const float buried=ground-root.z;
  if(buried>1e-3)base=1-smoothstep(0,.05,v.p.z*scale*stretch.y-buried);
  o.gnd=float4(below*(buried>1e-3?1:.8),base);
  o.n=normalize(lerp(lerp(nn,tn,normalBlend),tn,base));
  o.wrap=.4*(1-base);
 }else if(GC_VS_SNOW){
  // Plain snow of the zone: the painted colour map's 2 m average (the art
  // under the pile without its texture detail). The pixel shader eases the
  // ground's own art halfway toward it with height. The normal is smooth (above).
  o.gnd=float4(gcTerrainColor(o.wp.xy-gcOrigin.xy,2),1);
  o.n=nn;
  o.wrap=0;
 }else{
  // Debris takes the painted ground colour at its base and fades to its own
  // colour over the blend height.
  o.gnd=float4(below*.85*v.ex.x,contact.x>0?(1-smoothstep(0,1,saturate((o.wp.z-ground)/contact.x)))*contact.y:0);
  o.n=normalize(lerp(nn,tn,normalBlend));
 }
 o.own=float4(own.rgb,v.ex.x);o.mat=mat|(bits&0xf0000u);o.uv=v.uv;o.frost=frost;
 o.fog=drawInput.fog;o.cloud=drawInput.extra.x;o.wet=drawInput.extra.z;
#ifdef NATIVE_FIRE_BURN
 o.burn=f.burn;o.burnH=f.wp.z-f.root.z;
#endif

 // Point lamps per vertex: the pixel loop's terms at the vertex normal.
 float3 lamp=0,glow=0;
#if !GC_VS_SNOW
 {
  const float3 n=o.n;
  uint2 lightRange=nativePointLightRange(o.wp);
  [loop]for(uint k=lightRange.x;k<lightRange.y;++k){
   NativePointLight light=nativePointLights[nativePointLightGrid[k]];
   float3 delta=light.centerInverseRadiusSquared.xyz-o.wp;float d2=dot(delta,delta);
   float reachLight=1-d2*light.centerInverseRadiusSquared.w;if(reachLight<=0)continue;
   float incidence=dot(n,delta*rsqrt(max(d2,1e-12)));
   if(light.color.w<0){glow+=light.color.rgb*(reachLight*reachLight*saturate(incidence*.6+.4));continue;} // emissive surfaces
   float wrapFacing=saturate((incidence+.4)/1.4);if(wrapFacing<=0)continue;
   // Only the current grid cell's reaching lights with an active shadow slot
   // sample cubes. Fixed PCF, no blocker search or point temporal history.
   float pointVisibility=1;
#if GC_VS_POINT_SHADOWS
   [branch]if(light.shadowSlots.x>0&&light.shadowSlots.z>0)
    pointVisibility=nativePointVisibility(light,o.wp,n,incidence,0);
#endif
   lamp+=light.color.rgb*(reachLight*reachLight*wrapFacing*pointVisibility*(light.color.w>0?.65:1));
  }
  // The bounce light (cave_irradiance.h) at the vertex normal, as the
  // terrain under the cover takes it per pixel.
  lamp+=nativeCaveBounce(o.wp,n);
 }
#endif
 o.lamp=lamp;o.glow=glow;
 o.sunGap=f16tof32(inst.color.w&0xffffu);
 o.shadowSeed=inst.extra.w;
 o.sunTuft=(inst.color.w&0x1000000u)!=0?-1:((inst.color.w>>16)&255u)/255.0;
 o.fade=gcFadeWord(inst);
#if GC_PIXEL_MOTION
 float3 previous=o.wp;
 previous.xy-=gcWind.xy*(v.ex.y*scale)*gcWind.z*(drawInput.extra.y-drawInput.extra.w)*(1-tint.a);
 o.motionClip=mul(gcMotionPreviousClip,float4(previous,1));
#endif
 return o;
}
// Depth prepass: the same placement, only what the alpha test reads.
struct GcDepthOut{float4 p:SV_Position;float3 wp:TEXCOORD0;nointerpolation float snowHeightScale:TEXCOORD10;
 nointerpolation uint fade:TEXCOORD18;
#ifdef NATIVE_FIRE_BURN
 nointerpolation float2 burn:TEXCOORD19;float burnH:TEXCOORD22; // the burn dissolve (gcBurnCut), as the colour pass
#endif
#if GC_PS_KIND==4||GC_PS_KIND==5
 float2 uv:TEXCOORD3; // strands: their alpha-cut edge (gcStrandClip); plant cards: their art's alpha
#endif
#ifdef EID3D12
 nointerpolation uint owner:TEXCOORD21; // the drawn pool slot + 1 (owner culling, gcOwnerMarkCS)
#endif
};
GcDepthOut gcDepthVS(uint vertexId:SV_VertexID,uint instanceId:SV_InstanceID){
#ifdef GC_HOSTED_VS
 [branch]if(gcHostedPad(vertexId,gcDrawSlot(instanceId))){GcDepthOut gone=(GcDepthOut)0;gone.p=float4(0,0,-1,1);return gone;}
#endif
 const GcVertexFrame f=gcVertexFrame(vertexId,instanceId);
 GcDepthOut o;o.p=f.p;o.wp=f.wp;o.snowHeightScale=f.scale*f.stretch.y;o.fade=gcFadeWord(f.inst);
#ifdef NATIVE_FIRE_BURN
 o.burn=f.burn;o.burnH=f.wp.z-f.root.z;
#endif
#if GC_PS_KIND==4||GC_PS_KIND==5
 o.uv=f.v.uv;
#endif
#ifdef EID3D12
 o.owner=gcVisible[gcDrawBase+instanceId]+1;
#endif
 return o;
}
// Sun shadow caster (ground_cover_shadows): the same placement, projected
// into the sun map the shadow pass is drawing (renderer_shadows.cpp
// flush_native_shadows uploads that slice's index into shadowControl.y).
// Depth only: the cover's footprint clips are world-space details under
// props, which cast no visible shadow. Snow and sand piles never cast
// (gc_shadow_caster_mask).
// Sun caster: one instance of this pass's caster list (gcCasterListCS: in
// a close map, one per tuft, the far tuft meshes drawn with their near mesh).
StructuredBuffer<uint> gcCasterSlots:register(t66);
#ifdef GC_SHADOW_ALPHA
// Plant cards cast through their alpha test (gcShadowPS): the uv rides along.
struct GcShadowOut{float4 p:SV_Position;float2 uv:TEXCOORD3;};
GcShadowOut gcShadowVS(uint vertexId:SV_VertexID,uint instanceId:SV_InstanceID){
#else
float4 gcShadowVS(uint vertexId:SV_VertexID,uint instanceId:SV_InstanceID):SV_Position{
#endif
 const uint entry=gcCasterSlots[gcDrawBase+instanceId];
#ifdef GC_HOSTED_VS
 [branch]if(gcHostedPad(vertexId,entry&0x0fffffffu)){
#ifdef GC_SHADOW_ALPHA
  GcShadowOut gone=(GcShadowOut)0;gone.p=float4(0,0,-1,1);return gone;
#else
  return float4(0,0,-1,1);
#endif
 }
#endif
 GcVertexFrame f=gcVertexFrameAt(vertexId,entry&0x0fffffffu,shadowControl.y>0);
 // A thinned map's survivor grows across about its root (gcCasterListCS).
 f.wp.xy=f.root.xy+(f.wp.xy-f.root.xy)*(1+(entry>>28)/15.0);
#ifdef NATIVE_FIRE_BURN
 // A plant the burn dissolved (gcBurnCut, done 4 game s in) casts only its
 // stub's shadow.
 [branch]if(nativeBurnRow(1).w>0&&f.burn.x>0&&f.burn.y>=4)f.wp.z=min(f.wp.z,f.root.z+.06);
#endif
#ifdef GC_SHADOW_ALPHA
 GcShadowOut o;o.p=mul(shadowLight[shadowControl.y],float4(f.wp,1));o.uv=f.v.uv;
 return o;
#else
 return mul(shadowLight[shadowControl.y],float4(f.wp,1));
#endif
}
float3 gcRectSample(Texture2D t,float4 rect,float2 uv){
 return t.SampleGrad(gcWrap,rect.xy+frac(uv)*rect.zw,ddx(uv)*rect.zw,ddy(uv)*rect.zw).rgb;
}
)" R"(
struct GcPixel{float4 color:SV_Target0;float4 shadow:SV_Target1;float4 ambient:SV_Target2;};
// rt_ray_reconstruction (D3D12 only; append_ground_cover_guide_programs): the
// guide twins of the material programs also write DLSS Ray Reconstruction's
// guide targets 5-7 (native_shader.h NATIVE_RR_GUIDES) from what the shading
// below used: the normal turned to the viewer, the class roughness, the cover's colour.
#ifndef GC_RR_GUIDES
#define GC_RR_GUIDES 0
#endif
#if GC_RR_GUIDES
static float3 gcGuideNormal=float3(0,0,1),gcGuideAlbedo=float3(.5,.5,.5);static float gcGuideRoughness=1;
// The albedo guides' alpha (native_shader.h nativeGuideLight): none, the cover keeps its own lamps and bounce light.
static uint2 gcGuideLight=uint2(0xffffu,0);
#endif
// The sun and sky response of a cover surface (normal n, view v, sun l, sun
// visibility) at roughness r, as the terrain's S3 response: GGX of the sun,
// F0 .04, and at High the owned sky on the smooth classes (snow, ice, mud;
// none from roughness .7). Rain wetness lowers the roughness toward the
// soaked value wetRough (never rougher) and, below High, adds the ambient's
// Fresnel reflection by the wetness (no probe read), as on the terrain.
// Thin blades take the side facing the viewer. The sun lobe
// takes pi as on terrain (S3) and world objects (S2): the game's light is
// irradiance/pi, so cover highlights match the ground they stand on.
float3 gcMaterialResponse(float3 n,float3 v,float3 l,float visibility,float r,float wet,float wetRough){
 n=dot(n,v)<0?-n:n;
 const float roughness=clamp(materialWetRoughness(r,wetRough,wet),.08,1);
 const float3 h=normalize(l+v);const float nl=saturate(dot(n,l)),nv=max(saturate(dot(n,v)),1e-3);
 const float alpha2=roughness*roughness*roughness*roughness;
 const float fresnel=.04+.96*pow(1-saturate(dot(v,h)),5);
 float3 specular=nativeWorldSunDiffuse.rgb*visibility*(fresnel*materialGgx(saturate(dot(n,h)),nv,nl,alpha2)*3.14159265);
 const bool probe=nativeMaterialTerrainLevel>=3&&fogTemporal.z>.5&&fogEye.w>.5;
 const float environmentWeight=probe?1:wet;
 [branch]if(environmentWeight>0&&roughness<.7){
  const float3 rv=reflect(-v,n);
  float3 environment=nativeWorldAmbient.rgb;
  [branch]if(probe){
   float probeWidth,probeHeight,probeLevels;skyProbe.GetDimensions(0,probeWidth,probeHeight,probeLevels);
   float az=atan2(rv.y,rv.x)*(.5/3.14159265);az+=az<0?1:0;
   const float3 sky=skyProbe.SampleLevel(fogLinearClamp,float2(az,.5-asin(clamp(rv.z,-1,1))/3.14159265),roughness*(probeLevels-1)).rgb;
   environment=lerp(nativeWorldAmbient.rgb,sky,smoothstep(-.15,.2,rv.z));
  }
  const float2 brdf=materialEnvBrdf(roughness,nv);
  specular+=environment*(.04*brdf.x+brdf.y)*(saturate((.7-roughness)/.35)*nativeMaterialReflection*environmentWeight);
 }
 return specular;
}
)" R"(
// Pixel permutations, chosen per draw from the mesh's rule materials:
// GC_PS_KIND 0 procedural colour (plain, ground, wet, glow), 1 bark,
// 2 stone, 3 snow pile (terrain lighting per pixel; NATIVE_LOW when no lamp
// has a shadow slot this frame), 4 painted strands (seagrass, beach wrack).
// Cover lamps come from the vertex stage.
#ifndef GC_PS_KIND
#define GC_PS_KIND 0
#endif
// GC_SUN 0: sun shadows off (shadows setting, or no enabled map); GC_AO 0:
// no ambient occlusion share written (ao off); GC_SNOW_TRAILS 0: no snow
// trail field this frame.
#ifndef GC_SUN
#define GC_SUN 1
#endif
#ifndef GC_AO
#define GC_AO 1
#endif
#ifndef GC_SNOW_TRAILS
#define GC_SNOW_TRAILS 1
#endif
// GC_SUN_MASK: the depth prepass and the world's mask pass took the sun and
// cloud shadow of this pixel (t5, RG16F: x combined, y sun only; 2 = not
// shaded); the material pass runs with depth EQUAL.
#ifndef GC_SUN_MASK
#define GC_SUN_MASK 0
#endif
#if GC_SUN_MASK
#ifdef EID3D12
Texture2D<float2> gcShadowMask:register(t120); // the world mask's D3D12 slot (native_shader.h nativeShadowMask)
#else
Texture2D<float2> gcShadowMask:register(t5);
#endif
#endif
// The pixel's sun visibility (-1: an enabled map missing, shown as an
// error), with the temporal history; the one place a pixel shadow is read.
float gcPixelSunVisibility(GcOut i,float3 sun,float3 positionDx,float3 positionDy){
 float visibility=1;
#if GC_SUN
 [branch]if(shadowControl.x!=0||shadowBias[4].z>.5){
#if GC_PS_KIND==3
  visibility=nativeShadowVisibility(i.wp,positionDx,positionDy,i.p.xy,true);
#else
  {
   // Wide penumbrae from the tuft's contact-hardening value (placement);
   // contact-hard edges from this pixel's fixed small disk (the softness-0
   // filter: a wide disk per pixel missed the texture cache on every tap).
   float share=i.sunTuft<0?0:gcTuftShadowShare(i.sunGap);
   visibility=share>=1?i.sunTuft:gcSunVisibility(i.wp+sun*.05,i.groundSlope,i.shadowSeed,0,gcSunSoft()&&shadowBias[5].z>1.5?8:4);
   if(visibility>=0&&share>0&&share<1)visibility=lerp(visibility,i.sunTuft,share);
  }
#endif
  // The world's temporal history (cover writes it too): the visibility of
  // the same world point last frame, so swaying blades reproject correctly.
  // Exact pixel read: blades are a pixel or two wide, and a filtered read
  // would mix in the ground behind them.
  float2 historyUv;int2 historyPixel;
  [branch]if(visibility>=0&&all(isfinite(positionDx))&&all(isfinite(positionDy))&&
     nativeShadowHistoryAt(i.wp,positionDx,positionDy,historyUv,historyPixel))
   visibility=lerp(visibility,nativeShadowHistoryClamp(visibility,previousShadowVisibility.Load(int3(historyPixel,0))),shadowHistorySettings.z);
 }
#endif
 return visibility;
}
// The cover's alpha test, shared by the depth prepass and the material pass:
// fragments over a prop's current footprint (dithered over its margin) and,
// for the snow pile, buried fragments.
#ifdef NATIVE_FIRE_BURN
// The burn's dissolve of grass, bushes and leafy cover (user, cand-1128: no
// shrinking): after their char (1.5 game s from the tip down) a per-plant
// noise eats them over 2.5 s down to a short charred stub (6 cm: grass keeps
// some texture, no flat spots). Shared by the depth prepass and the colour
// pass (the alpha-test path), so both cut the same pixels. Returns the cut's
// margin (negative: gone); deadwood, mushrooms and succulents (a negative
// burn amount) never dissolve.
float gcBurnCut(float3 wp,float2 raw,float h){
 [branch]if(nativeBurnRow(1).w<=0||raw.x<=0||raw.y<1.5)return 1;
 const float d=raw.x*saturate((raw.y-1.5)/2.5)*smoothstep(.06,.1,h);
 const float n=nativeSnowNoise(wp.xy*6.1+wp.z*4.3)*.7+nativeSnowNoise(wp.xy*17.3+wp.z*11.1)*.3;
 return n+.02-d*1.05;
}
#endif
void gcCoverClip(float3 wp,float2 pixel,float snowHeightScale,uint fade){
 // Near/far mesh crossfade: one screen-space dither (interleaved gradient
 // noise, offset per tuft) split at the cut, so the two meshes of a tuft
 // cover complementary pixels.
 [branch]if(fade!=0){
  const float noise=frac(52.9829189*frac(dot(pixel,float2(.06711056,.00583715)))+(fade>>16)/65536.0+gcSwitches.x);
  const float cut=(fade&255u)/255.0;
  clip((fade&256u)!=0?noise-cut:cut-noise-1e-6);
 }
 // A surviving centre can still have blades or debris crossing a prop. Clip
 // their fragments against the same current footprint, including its margin.
 // Hosted plants (GC_HOSTED_ART) grow on the props themselves: the footprint
 // of their own host would clip them all (D3D12 drew only their prepass).
#ifndef GC_HOSTED_ART
 float blocked=gcObjectMask.SampleLevel(gcClamp,(wp.xy-gcObjectWindow.xy)*gcObjectWindow.zw,0);
 uint2 footprintPixel=uint2(int2(floor(wp.xy*64)));
 float footprintThreshold=((gcHash(footprintPixel.x*73856093u^footprintPixel.y*19349663u)&65535u)+.5)/65536;
 clip(1-blocked-footprintThreshold);
#endif
#if GC_PS_KIND==3
 // Reject buried fragments even between vertices on a terrain crease. Dither
 // the remaining intersection; discarded pixels retain terrain depth/colour.
 float rise=wp.z-gcOrigin.z-gcHeight(gcGround,wp.xy-gcOrigin.xy);
 clip(gcSnowCoverage(rise,snowHeightScale)-gcSnowDither(uint2(pixel)));
#endif
}
#if GC_PS_KIND==4
// Strands (kind 4: make_seagrass, make_kelp): uv.x across the blade, uv.y
// its height t plus 2 per blade. Besides the cover's test, their wavy
// alpha-cut edge: it cuts in by a slow wave per blade, and only where the
// blade is wide enough on screen to show it, so narrow and distant blades
// never shimmer (pixels: blade width in pixels, from fwidth(uv.x)).
float gcStrandT(float2 uv){return uv.y-2*floor(uv.y*.5);}
float gcStrandPixels(float2 uv){return 1/max(fwidth(uv.x),1e-4);}
void gcStrandClip(float2 uv,float pixels){
 const float t=gcStrandT(uv),blade=floor(uv.y*.5),across=abs(uv.x*2-1);
 const float wave=.5+.5*sin(t*23+blade*2.4)*sin(t*9.1+blade*5.3);
 clip(1-(.12+.22*wave)*saturate((pixels-3)*.2)-across);
}
#endif
#if GC_PS_KIND==5
// Plant cards (kind 5; Tools/export-desert-plants.py): floor(uv.x) is the art
// field (bits 0-2 the atlas: 0 tree02, 1 tree04, 2 bush03, 3 bushset01,
// 4 bushset02, 7 none, procedural colour; bit 3 no alpha cut), frac(uv) the
// atlas uv. Every vertex of a triangle shares its field, so the derivatives
// are the atlas uv's. Missing art (gcSwitches.w bits 0, 2-5) draws opaque,
// and the material pass shows it magenta.
bool gcPlantArtMissing(uint art){const uint a=art&7u;return a<5u&&(uint(gcSwitches.w)&(a==0u?1u:2u<<a))==0;}
float4 gcPlantTexel(float2 uv){
 const uint art=uint(uv.x);const float2 t=frac(uv),dx=ddx(uv),dy=ddy(uv);
 float4 c=1;
 [branch]if((art&7u)==0u)c=gcBark.SampleGrad(gcWrap,t,dx,dy);
 else [branch]if((art&7u)==1u)c=gcPlantTree04.SampleGrad(gcWrap,t,dx,dy);
 else [branch]if((art&7u)==2u)c=gcPlantBush03.SampleGrad(gcWrap,t,dx,dy);
 else [branch]if((art&7u)==3u)c=gcPlantBushset01.SampleGrad(gcWrap,t,dx,dy);
 else [branch]if((art&7u)==4u)c=gcPlantBushset02.SampleGrad(gcWrap,t,dx,dy);
#ifdef GC_HOSTED_ART
 else [branch]if((art&7u)==5u)c=gcHostedArt.SampleGrad(gcWrap,t,dx,dy);
 else [branch]if((art&7u)==6u)c=gcCaveArt.SampleGrad(gcWrap,t,dx,dy);
#endif
 if((art&8u)!=0||gcPlantArtMissing(art))c.a=1;
 return c;
}
void gcPlantClip(float2 uv){clip(gcPlantTexel(uv).a-.5);}
#ifdef GC_SHADOW_ALPHA
void gcShadowPS(GcShadowOut i){gcPlantClip(i.uv);}
#endif
#endif
// The depth prepass writes the world's sun-shadow receiver record (renderer
// resolve_world_shadow_mask, native_shader.h nativeShadowMaskPS): target 0
// the rest (shadow-lookup) position minus the point reconstructed from the
// D24-rounded depth, w flags (1 receiver, 2 temporal history); target 1 the
// terrain-normal offset normal (none: the octahedral centre). The lookup is
// the cover's own: 5 cm toward the sun for cover, the surface for the snow
// pile, both with the temporal history.
float gcDepth24(float z){return round(saturate(z)*16777215.0)/16777215.0;}
// GC_DEPTH_OWNER (D3D12, owner culling): target 2 takes the fragment's pool
// slot + 1, so after the prepass each covered pixel holds the instance whose
// fragment the material pass's EQUAL test will shade there.
#if !defined(EID3D12)||!defined(GC_DEPTH_OWNER)
#undef GC_DEPTH_OWNER
#define GC_DEPTH_OWNER 0
#endif
struct GcDepthResult{float4 rest:SV_Target0;float2 normal:SV_Target1;
#if GC_DEPTH_OWNER
 uint owner:SV_Target2;
#endif
};
GcDepthResult gcDepthPS(GcDepthOut i){
#if GC_PS_KIND==5
 // The card's art before any clip: its uv derivatives need the whole quad
 // (DXIL discard ends a lane; the material pass samples the same way).
 const float plantAlpha=gcPlantTexel(i.uv).a;
#endif
 gcCoverClip(i.wp,i.p.xy,i.snowHeightScale,i.fade);
#if defined(NATIVE_FIRE_BURN)&&(GC_PS_KIND==0||GC_PS_KIND==1||GC_PS_KIND==4||GC_PS_KIND==5)
 clip(gcBurnCut(i.wp,i.burn,i.burnH));
#endif
#if GC_PS_KIND==4
 gcStrandClip(i.uv,gcStrandPixels(i.uv));
#elif GC_PS_KIND==5
 clip(plantAlpha-.5);
#endif
 float3 rest=i.wp;
#if GC_PS_KIND!=3
 if(dot(nativeWorldSunDirection.xyz,nativeWorldSunDirection.xyz)>1e-12)rest+=normalize(nativeWorldSunDirection.xyz)*.05;
#endif
 GcDepthResult r;
 r.rest=float4(rest-fogUnproject(i.p.xy*fogScreen.xy,gcDepth24(i.p.z)),3);
 r.normal=float2(.5,.5);
#if GC_DEPTH_OWNER
 r.owner=i.owner;
#endif
 return r;
}
)" R"(
#if GC_PIXEL_MOTION||GC_RR_GUIDES
#define gcPS gcShade // the shading; gcPS below adds the motion targets (and the guide targets)
#endif
GcPixel gcPS(GcOut i){
 float3 positionDx=ddx(i.wp),positionDy=ddy(i.wp);
#if GC_PS_KIND==5
 const float4 plantTexel=gcPlantTexel(i.uv); // before any clip, as the derivatives above
#endif
 gcCoverClip(i.wp,i.p.xy,i.snowHeightScale,i.fade);
#if defined(NATIVE_FIRE_BURN)&&(GC_PS_KIND==0||GC_PS_KIND==1||GC_PS_KIND==4||GC_PS_KIND==5)
 const float burnCut=gcBurnCut(i.wp,i.burn,i.burnH);clip(burnCut);
#endif
#if GC_PS_KIND==4
 const float strandPixels=gcStrandPixels(i.uv);gcStrandClip(i.uv,strandPixels);
#elif GC_PS_KIND==5 && !GC_SUN_MASK
 clip(plantTexel.a-.5); // masked: the prepass's alpha
#endif
 // Thin tufts keep no AO share: the horizon AO of their own blades is noise,
 // while the ground between them still darkens from the blades' depth.
 const bool thin=(i.mat&0x10000u)!=0;const uint surfaceClass=(i.mat>>17)&7u;i.mat&=15u;
 float3 n=normalize(i.n);
 float3 alb=i.alb;
 float3 groundNormal=n; // snow piles: the terrain's normal under them (below)
 float2 snowSurface=float2(.5,-1); // snow piles on terrain 2.0 (S3): the ground's (height, roughness)
#if GC_PS_KIND==3
 {
  float2 p=i.wp.xy-gcOrigin.xy;
  float rise=i.wp.z-gcOrigin.z-gcHeight(gcGround,p);
  // Smooth pile normal; the deformed triangles' own normal only where a
  // trail cuts the pile (its walls are steeper than the mesh resolves).
#if GC_SNOW_TRAILS
  const float2 trailRaw=snowTrailRaw(nativeSnowTrail,gcSnowWindow,gcSnowTiles,i.wp.xy);
#else
  const float2 trailRaw=0; // snowTrailRaw without a field
#endif
  float cut=snowTrailCompaction(trailRaw);
  // The burial sinks the pile's outer rings, so it leaves the ground where
  // its smooth normal is already tilted: give that line the terrain's
  // normal and bring the pile's in over its first tenth of height.
  const float3 terrainNormal=gcGroundNormalLoop(gcGround,p);groundNormal=terrainNormal;
  n=normalize(lerp(terrainNormal,n,smoothstep(0,.1*i.snowHeightScale,rise)));
  n=normalize(lerp(n,gcSnowNormal(terrainNormal,positionDx,positionDy,rise,i.snowHeightScale),cut));
  float3 art=0;
  float ease=.5*smoothstep(.02*i.snowHeightScale,.3*i.snowHeightScale,rise);
  // Terrain 2.0 (gcSnowMaterials.z: the map's table entry + 1, 0 while 2.0
  // does not draw its ground): the ground the pile stands on, as walkable
  // ground draws it (the material cache where it holds that texel). The
  // table, styles, noise and cache views are the frame's native pixel
  // bindings (renderer_terrain.cpp set_native_terrain_frame); s9 is the
  // contact sampler while piles draw. Toward the top its detail eases
  // halfway (in footprint, toward 2 m) to its own plain colour: the vertex
  // stage's plain colour (gnd) is the 1.0 tile art's colour map, not 2.0's
  // ground, so the pile's outline showed on 2.0 ground (arcs in the albedo
  // only; save931/save1164 A/B, 2026-10-31).
  [branch]if(gcSnowMaterials.z>0){
   float coarse=exp2(ease*max(log2(2/max(max(length(positionDx),length(positionDy)),1e-4)),0));
   float3 dx=positionDx*coarse,dy=positionDy*coarse;
   // The same reads take the ground's (height, roughness) at the material
   // level (S3), so the pile gets the terrain snow's relief and crevices.
   bool cached=false;t2Surface=nativeMaterialTerrainLevel>0;
   [branch]if(terrain2CacheParams[0].x>0)cached=terrain2CacheTap(i.wp.xy,dx.xy,dy.xy,t2Surface,false,art,snowSurface);
   float snowMiss;
   [branch]if(!cached)art=terrain2FlatColor(gcSnowMaterials.z-1u,i.wp.xy,dx,dy,terrainNormal,snowSurface,snowMiss);
   if(!t2Surface)snowSurface=float2(.5,-1);
   i.gnd.rgb=art*snowTrailPackedTone(trailRaw);
  }
  // Missing terrain art is visible, never disguised by the coarse colour map.
  else if(!contactTerrainArtMap(p,positionDx.xy,positionDy.xy,gcSnowMaterials.xy,art)){
   GcPixel missing;missing.color=float4(1,0,1,1);missing.shadow=0;missing.ambient=0;return missing;
  }
  // The ground's art runs on over the pile and eases only halfway to the
  // plain colour toward its top: no colour step where it leaves the ground.
  else i.gnd.rgb=lerp(art,i.gnd.rgb,ease)*snowTrailPackedTone(trailRaw);
  // S3 relief as the terrain draws it (terrainReliefNormal): the baked
  // height's screen derivatives, in uniform flow, tilt the pile normal; a
  // quad with a pixel lacking the height takes none, so nothing steps.
  const float snowHeight=snowSurface.x*nativeMaterialTerrainRelief,snowHas=snowSurface.y>=0?1:0;
  const float2 snowHeightD=float2(ddx_fine(snowHeight),ddy_fine(snowHeight));
  [branch]if(snowHas>0&&ddx_fine(snowHas)==0&&ddy_fine(snowHas)==0)n=terrainReliefNormal(n,positionDx,positionDy,snowHeightD);
 }
#endif

#if GC_PS_KIND==1
 { // the game's tree bark and log end grain
  // Missing art must be visible, never disguised as plain-coloured wood.
  if((uint(gcSwitches.w)&1u)==0){GcPixel missing;missing.color=float4(1,0,1,1);missing.shadow=0;missing.ambient=0;return missing;}
  float3 tex=i.uv.x>5?gcRectSample(gcBark,gcEndRect,saturate(i.uv-10)*.999):gcRectSample(gcBark,gcBarkRect,i.uv)*1.35;
  alb=tex*i.own.rgb*i.own.a;
 }
#elif GC_PS_KIND==0
 if(i.mat==4u||i.mat==5u){
  // Slab fragments and stains use the painted cave tile art and its colour.
  alb=lerp(alb,gcTerrainColor(i.wp.xy-gcOrigin.xy,0),.35);
  if(i.mat==5u)alb*=.5;
 }
#elif GC_PS_KIND==4
 [branch]if(i.mat==7u){
  // Painted strand (EI's soft hand-painted foliage, not photographic): a pale
  // midrib, darker rims, faint long veins and soft banding along the blade,
  // the tip lighter and warmer where light passes through it. Fine detail
  // fades out where the blade is too narrow on screen to carry it.
  const float t=gcStrandT(i.uv),blade=floor(i.uv.y*.5),across=abs(i.uv.x*2-1);
  const float detail=saturate((strandPixels-4)*.15);
  const float rib=1-smoothstep(.04,.24,across),rim=smoothstep(.5,.95,across);
  const float veins=(.5+.5*cos(across*18.85))*(1-rib)*detail;
  const float band=sin(t*29+blade*1.7+across*1.5)*detail;
  alb*=1+(.24*rib-.3*rim)*(.4+.6*detail)-.08*veins+.05*band;
  alb=lerp(alb,alb*float3(1.18,1.14,.82),.45*smoothstep(.55,1,t));
 }
 // Beach wrack drying on the sand: dark olive-brown strands whose edges dry
 // paler in soft blotches, a darker damp midrib, and a faint wet sheen along
 // it (every wrack strand lies within 1.4 m of the waterline: fd_beach).
 float wrackSheen=0;
 [branch]if(i.mat==8u){
  const float t=gcStrandT(i.uv),blade=floor(i.uv.y*.5),across=abs(i.uv.x*2-1);
  const float detail=saturate((strandPixels-4)*.15);
  const float edge=smoothstep(.4,.95,across),rib=1-smoothstep(.05,.3,across);
  const float blotch=.5+.5*sin(t*17+blade*3.1)*sin(t*6.3+blade*1.3);
  alb=lerp(alb,alb*float3(1.6,1.5,1.25)+float3(.05,.04,.02),edge*(.25+.45*blotch)*(.5+.5*detail));
  alb*=1-.16*rib*detail;
  wrackSheen=rib*detail;
 }
#elif GC_PS_KIND==5
 {
  const uint art=uint(i.uv.x);
  if(gcPlantArtMissing(art)){GcPixel missing;missing.color=float4(1,0,1,1);missing.shadow=0;missing.ambient=0;return missing;}
  // The art's colour without its cut-out texels: DXT1 cut-outs are black,
  // so the filtered colour over its alpha is the leaf's own at the edges.
  const float3 art3=plantTexel.rgb/max(plantTexel.a,1./255);
#ifdef GC_HOSTED_ART
  [branch]if((art&7u)<7u)alb*=lerp(dot(art3,float3(.3,.59,.11)).xxx,art3,floor(i.uv.y)*.01);
#else
  [branch]if((art&7u)<5u)alb*=lerp(dot(art3,float3(.3,.59,.11)).xxx,art3,floor(i.uv.y)*.01);
#endif
 }
#elif GC_PS_KIND==2
 if((uint(gcSwitches.w)&2u)!=0){ // the rock art of the placed stone props, triplanar
  float3 w3=pow(abs(n),4);w3/=dot(w3,1);
  float3 st=gcRectSample(gcStone,gcStoneRect,i.wp.xy*.45)*w3.z+gcRectSample(gcStone,gcStoneRect,i.wp.xz*.45)*w3.y+
            gcRectSample(gcStone,gcStoneRect,i.wp.yz*.45)*w3.x;
  alb=st*1.1*i.own.rgb*i.own.a;
 }
#endif
 alb=lerp(alb,i.gnd.rgb,i.gnd.w);
 alb=lerp(alb,float3(.92,.95,1),i.frost*saturate(n.z*1.8-.6));
 // Snow build-up on grass and ground cover while it snows (the cover in
 // gcSnowStep.w): most of it lies on the ground under the blades (the blade
 // bases, which carry the ground colour, take the ground's snow), and the
 // blades themselves only a dusting on up-facing tips, capped at 55%, so
 // grass never turns fully white (d9bc4d22 user note).
 [branch]if(gcSnowStep.w>0){
  float2 g=i.wp.xy/1.1,gi=floor(g),gf=g-gi;gf=gf*gf*(3-2*gf);
  float4 hc=frac(sin(float4(dot(gi,float2(12.9898,78.233)),dot(gi+float2(1,0),float2(12.9898,78.233)),
                            dot(gi+float2(0,1),float2(12.9898,78.233)),dot(gi+1,float2(12.9898,78.233))))*43758.5453);
  float h=lerp(lerp(hc.x,hc.y,gf.x),lerp(hc.z,hc.w,gf.x),gf.y);
  float patchy=saturate(gcSnowStep.w*1.4-h*.6);
  float tip=1-i.gnd.w;
  alb=lerp(alb,float3(.93,.95,1),(.55*patchy*saturate(n.z*1.6-.2)*tip+.85*saturate(gcSnowStep.w*1.2)*i.gnd.w)*gcShelterKeep(i.wp));
 }
 // Rain-wet cover (Medium and up, as the material response; the tuft's
 // wetness from gcPrepCS): porous bark, stone and the ground-coloured bases
 // darken as the wet ground does; blades and leaves shed water (a third).
 // Snow piles and the painted strands (already wet) take none.
#if GC_PS_KIND==3||GC_PS_KIND==4
 const float wet=0;
#else
 const float wet=nativeMaterialTerrainLevel>=2?i.wet:0;
 alb=lerp(alb,pow(saturate(alb),1.4)*.72,wet*(GC_PS_KIND==0?lerp(.3,1,i.gnd.w):GC_PS_KIND==5?.3:1));
#endif
 // Fire burn (nativeBurnAt): burnt grass and plants char black (the stubble
 // of gcVertexFrameAt) with embers on the blades while they burn.
#ifdef NATIVE_FIRE_BURN
 float3 burnGlow=0;
#endif
#if defined(NATIVE_FIRE_BURN)&&(GC_PS_KIND==0||GC_PS_KIND==1||GC_PS_KIND==4||GC_PS_KIND==5)
 // The vertex stage decides what burns (i.burn.x 1: its root burns; the
 // hosted living moss, lichen and vines too, which char in place).
 [branch]if(nativeBurnRow(1).w>0&&i.burn.x!=0&&i.burn.y>=0){
  const float2 raw=float2(abs(i.burn.x),i.burn.y),burn=nativeBurnPhase(raw);
  // The char runs from the tip down over 1.5 game s: its front falls from
  // 1.2 m to the root, a little ragged (user, cand-1128).
  const float front=1.2*(1-raw.x*saturate(raw.y/1.5));
  const float charred=raw.x*smoothstep(front-.12,front+.04,i.burnH+(nativeSnowNoise(i.wp.xy*9.7)-.5)*.12);
  // Charred: sooty brown-black, lighter ash on some tips.
  const float tip=nativeSnowNoise(i.wp.xy*5.3);
  alb=lerp(alb,lerp(float3(.07,.05,.035),float3(.3,.29,.27),smoothstep(.65,.9,tip)*(1-i.gnd.w)),charred*.9);
  // Embers just behind the fire front, and a thin glowing rim on the
  // dissolve's edge while it eats the plant.
  burnGlow=nativeBurnEmber(i.wp,max(nativeBurnFront(raw),burn.x*.35))*(1-.6*i.gnd.w);
  [branch]if(i.burn.x>0&&raw.y>1.5&&raw.y<4.2)burnGlow+=float3(1.,.35,.06)*(1-smoothstep(0,.06,burnCut))*1.5;
 }
#endif
)" R"(
 float3 sun=dot(nativeWorldSunDirection.xyz,nativeWorldSunDirection.xyz)>1e-12?normalize(nativeWorldSunDirection.xyz):float3(0,0,1);
 // The terrain's own facing (or its full-sun comparison) blended to wrapped
 // light for thin cover above the base.
 // Snow piles take the dome's sun facing only where it exceeds the ground's
 // (6fb711a4): under the game's max(ambient, sun*facing) a lee half
 // tilted a few degrees past flat fell to pure ambient, the full-shadow
 // colour, a dark underlay on every pile (save1169; gone with the terrain
 // normal). The sunward half still shows the pile's shape.
 float terrainFacing=gcWind2.z>0?1:GC_PS_KIND==3?max(saturate(dot(n,sun)),saturate(dot(groundNormal,sun))):saturate(dot(n,sun));
 float facing=lerp(terrainFacing,saturate((dot(n,sun)+.4)/1.4),saturate(i.wrap/.4));
#if GC_SUN_MASK
 const float2 shadowMask=gcShadowMask.Load(int3(i.p.xy,0));
 float visibility=shadowMask.x>1.5?1:shadowMask.x,sunVisibility=shadowMask.x>1.5?1:shadowMask.y;
#else
 float visibility=gcPixelSunVisibility(i,sun,positionDx,positionDy);
 // Cloud shadow joins the sun shadow as one visibility (min), as on world
 // surfaces; the shadow target keeps the sun term only, like nativePS.
 float sunVisibility=visibility;
 if(visibility>=0)visibility=min(visibility,i.cloud);
#endif
 float3 local=0,glow=0;
 #if GC_PS_KIND==3
 {
  // Snow is terrain: use its grazing-light response and full point-shadow
  // filter, rather than the wrapped, reduced-tap foliage receiver.
  NativeOutput terrain=(NativeOutput)0;
  terrain.worldPosition=i.wp;terrain.shadowPosition=i.wp;terrain.worldNormal=groundNormal; // lamps: never darker than the ground either
  terrain.pointMaterial=1;
  local=nativePointLighting(terrain,glow);
 }
#else
 local=i.lamp;glow=i.glow;
#endif
 GcPixel result;
 if(visibility<0){result.color=float4(1,0,1,1);result.shadow=float4(1,0,0,1);result.ambient=0;return result;}
 float3 directional=nativeWorldSunDiffuse.rgb*facing*visibility;
 float3 c=alb*(saturate(max(nativeWorldAmbient.rgb,directional)+local)+glow);
#ifdef NATIVE_FIRE_BURN
 c+=burnGlow;
 // fire_burn_debug_view: 1 yellow where the vertex stage evaluated the
 // burn (burnable), cyan not; 2 red the flame, green the char.
 [branch]if(nativeBurnRow(1).w>0&&nativeBurnRow(1).y>0)
  c=nativeBurnRow(1).y<1.5?(i.burn.y>=0?float3(1,1,0):float3(0,1,1)):float3(nativeBurnPhase(float2(abs(i.burn.x),i.burn.y)),0);
#endif
 #if GC_PS_KIND==0
 if(i.mat==6u)c+=i.alb*float3(.08,.24,.17);
 #elif GC_PS_KIND==4
 [branch]if(wrackSheen>0){ // the wet wrack midrib: a small, soft sun glint
  const float3 halfway=normalize(sun+normalize(gcEye.xyz-i.wp));
  c+=nativeWorldSunDiffuse.rgb*(visibility*.1*wrackSheen*pow(saturate(dot(n,halfway)),24));
 }
#endif
 // Reduced AO on debris: full horizon AO darkened its rims and made it stand out.
 #if GC_AO
 float4 share=aoSurfaceShare(c,alb*(saturate(directional+local)+glow),thin,GC_PS_KIND==3);
#else
 const float4 share=0; // no ambient target bound
#endif
 float3 ambientShare=share.rgb;
#if GC_PS_KIND!=4
 // Material response as the terrain it stands on (S3): GGX of the sun at its
 // class roughness (bark: the world objects'), High adds the sky on the
 // smooth classes; added after the AO share, so AO never darkens it.
 [branch]if(nativeMaterialTerrainLevel>=2&&visibility>0)
  c+=gcMaterialResponse(n,normalize(fogEye.xyz-i.wp),sun,visibility,
                        GC_PS_KIND==1?saturate(.75+nativeMaterialWorldRoughness):
                        GC_PS_KIND==3&&snowSurface.y>=0?snowSurface.y: // the ground's roughness, crevices packed in
                        nativeMaterialTerrainRough[surfaceClass>>2][surfaceClass&3u],
                        wet,GC_PS_KIND==0||GC_PS_KIND==5?kWetFoliageRoughness:kWetRoughness); // blades and leaves: the leaves' wet roughness
#endif
#if GC_RR_GUIDES
 {const float3 guideView=normalize(fogEye.xyz-i.wp);
  gcGuideNormal=dot(n,guideView)<0?-n:n;gcGuideAlbedo=alb;
  // A traced frame (its lamps and bounce volume are off in this draw's constants, as the world's twins'):
  // the lighting factor shaded with, the fog's share, a lit receiver with both the terrain and the unit
  // flag, which only the cover carries (the traced passes: the ground's facing rule, a unit's self-hit
  // distance, no traced ambient occlusion).
  [branch]if(gcDrawTraced!=0){
   const uint3 lit=uint3(saturate(max(nativeWorldAmbient.rgb,directional)+local)*127+.5);
   gcGuideLight=uint2(lit.r|(lit.g<<7)|0xc000u,lit.b|(uint(saturate(i.fog.w)*255+.5)<<7)|0x8000u);
  }
#if GC_PS_KIND!=4
  // The roughness of the response above (strands have none: matte).
  gcGuideRoughness=clamp(materialWetRoughness(GC_PS_KIND==1?saturate(.75+nativeMaterialWorldRoughness):
                                              GC_PS_KIND==3&&snowSurface.y>=0?snowSurface.y:
                                              nativeMaterialTerrainRough[surfaceClass>>2][surfaceClass&3u],
                                              GC_PS_KIND==0?kWetFoliageRoughness:kWetRoughness,wet),.08,1);
#endif
 }
#endif
 c=c*i.fog.w+i.fog.rgb;ambientShare*=i.fog.w;
 result.color=float4(c,1);result.shadow=float4(sunVisibility,0,0,1);result.ambient=float4(ambientShare,share.a);
 return result;
}
#if GC_PIXEL_MOTION||GC_RR_GUIDES
#undef gcPS
// The material pass's entry with the object motion (GC_PIXEL_MOTION): the
// blade's motion since last frame in render pixels, unjittered, and its depth.
// GC_RR_GUIDES: with the guide targets (the kinds without object motion write none there).
#if GC_RR_GUIDES
struct GcPixelMotion{float4 color:SV_Target0;float4 shadow:SV_Target1;float4 ambient:SV_Target2;
#if GC_PIXEL_MOTION
 float2 motion:SV_Target3;float depth:SV_Target4;
#endif
 float4 guideNormal:SV_Target5;float4 guideDiffuse:SV_Target6;float4 guideSpecular:SV_Target7;};
#else
struct GcPixelMotion{float4 color:SV_Target0;float4 shadow:SV_Target1;float4 ambient:SV_Target2;float2 motion:SV_Target3;float depth:SV_Target4;};
#endif
GcPixelMotion gcPS(GcOut i){
 const GcPixel shaded=gcShade(i);
 GcPixelMotion r;r.color=shaded.color;r.shadow=shaded.shadow;r.ambient=shaded.ambient;
#if GC_PIXEL_MOTION
 const float2 previous=float2(i.motionClip.x/i.motionClip.w*.5+.5,.5-i.motionClip.y/i.motionClip.w*.5)*gcMotionJitter.zw;
 r.motion=previous-(i.p.xy-gcMotionJitter.xy);r.depth=i.p.z;
#endif
#if GC_RR_GUIDES
 r.guideNormal=float4(gcGuideNormal,gcGuideRoughness);
 r.guideDiffuse=float4(saturate(gcGuideAlbedo),gcGuideLight.x/65535.0);
 r.guideSpecular=float4(saturate(rrSpecularAlbedo(float3(.04,.04,.04),gcGuideRoughness*gcGuideRoughness,
                                                  dot(gcGuideNormal,normalize(fogEye.xyz-i.wp)))),gcGuideLight.y/65535.0); // alpha 0: no traced light (the cover keeps its own lamps and bounce light)
#endif
 return r;
}
#endif
)";

// ---------------------------------------------------------------- meshes
// Independently authored procedural meshes of the approved prototype
// (Prototypes/ground_cover/ground_cover.cpp, C-v4), unit-sized.
float lattice(int x, int y, std::uint32_t seed) {
    return mesh_hash(std::uint32_t(x) * 73856093u ^ std::uint32_t(y) * 19349663u ^ seed) * (1.0f / 4294967296.0f);
}
float value_noise(float x, float y, std::uint32_t seed) {
    const int ix = int(std::floor(x)), iy = int(std::floor(y));
    float fx = x - ix, fy = y - iy;
    fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy);
    const float a = lattice(ix, iy, seed), b = lattice(ix + 1, iy, seed), c = lattice(ix, iy + 1, seed), d = lattice(ix + 1, iy + 1, seed);
    return (a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy;
}

// Tuft of curved tapered blades: darker root (ao), tip slightly own-coloured, wind ~ height^2.
GcMesh make_blades(int blades, float width, std::uint32_t seed, float tip_mix, V3 tip, float spread = .3f, int segs = 3) {
    GcMesh m; Rng r(seed);
    for (int b = 0; b < blades; ++b) {
        // Roots spread over a disc and lean in mixed directions: a full base,
        // not a fan from one point.
        const float a = r.r(0, 6.283f), rad = std::sqrt(r.f()) * spread, hgt = r.r(0.6f, 1.0f);
        const float lean = r.r(0.05f, 0.35f), la = a + r.r(-1.3f, 1.3f), face = la + r.r(-0.6f, 0.6f) + 1.57f;
        const float bx = std::cos(a) * rad, by = std::sin(a) * rad, dx = std::cos(la), dy = std::sin(la);
        const float fx = std::cos(face), fy = std::sin(face);
        const auto base = std::uint32_t(m.v.size());
        for (int s = 0; s <= segs; ++s) {
            const float t = float(s) / segs, w = width * (1 - t * 0.85f) * 0.5f;
            const float cx = bx + dx * lean * t * t * hgt, cy = by + dy * lean * t * t * hgt, cz = hgt * (t - 0.18f * t * t * lean);
            const V3 n{-dx * 0.4f + fy * 0.2f, -dy * 0.4f - fx * 0.2f, 0.9f};
            const float col[4]{tip.x, tip.y, tip.z, tip_mix * t * t};
            const float ao = 0.68f + 0.6f * t;
            if (s == segs) { add(m, {cx, cy, cz}, n, col, .5f, t, ao, t * t * hgt); break; }
            add(m, {cx - fx * w, cy - fy * w, cz}, n, col, 0, t, ao, t * t * hgt);
            add(m, {cx + fx * w, cy + fy * w, cz}, n, col, 1, t, ao, t * t * hgt);
        }
        for (int s = 0; s < segs - 1; ++s) { const std::uint32_t q = base + s * 2; tri(m, q, q + 1, q + 2); tri(m, q + 1, q + 3, q + 2); }
        const std::uint32_t q = base + (segs - 1) * 2; tri(m, q, q + 1, q + 2);
    }
    return m;
}

GcMesh make_ico(std::uint32_t seed, float noise, float z_scale, bool faceted, V3 col, float mix) {
    const float t = 1.618034f;
    std::vector<V3> v = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
                         {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
    std::vector<std::uint32_t> f = {0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4, 11, 10, 2,
                                    10, 7, 6, 7, 1, 8, 3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9, 4, 9, 5,
                                    2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1};
    for (auto& p : v) p = unit3(p);
    std::vector<std::uint32_t> nf;
    const auto mid = [&](std::uint32_t a, std::uint32_t b) {
        const V3 m = unit3(v[a] + v[b]);
        for (std::uint32_t i = 12; i < v.size(); ++i)
            if (std::fabs(v[i].x - m.x) + std::fabs(v[i].y - m.y) + std::fabs(v[i].z - m.z) < 1e-5f) return i;
        v.push_back(m); return std::uint32_t(v.size() - 1);
    };
    for (std::size_t i = 0; i < f.size(); i += 3) {
        const std::uint32_t a = f[i], b = f[i + 1], c = f[i + 2], ab = mid(a, b), bc = mid(b, c), ca = mid(c, a);
        const std::uint32_t q[] = {a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca};
        nf.insert(nf.end(), q, q + 12);
    }
    f.swap(nf);
    Rng r(seed);
    for (auto& p : v) {
        const float k = 1.0f + noise * (value_noise(p.x * 1.7f + 5, p.y * 1.7f + p.z * 1.3f, seed) * 2 - 1) + noise * 0.3f * (r.f() - 0.5f);
        p.x *= k; p.y *= k * 0.85f; p.z = std::max(p.z * k * z_scale, -0.15f * z_scale);
    }
    GcMesh m;
    const float c[4]{col.x, col.y, col.z, mix};
    const auto ao_at = [&](float z) { return 0.62f + 0.5f * std::clamp(z / z_scale, 0.0f, 1.0f); };
    if (faceted) {
        for (std::size_t i = 0; i < f.size(); i += 3) {
            V3 n = unit3(cross3(v[f[i + 1]] - v[f[i]], v[f[i + 2]] - v[f[i]]));
            if (dot3(n, v[f[i]]) < 0) n = n * -1;
            const auto base = std::uint32_t(m.v.size());
            for (int k = 0; k < 3; ++k) add(m, v[f[i + k]], n, c, 0, 0, ao_at(v[f[i + k]].z), 0);
            tri(m, base, base + 1, base + 2);
        }
    } else {
        std::vector<V3> acc(v.size(), V3{0, 0, 0});
        for (std::size_t i = 0; i < f.size(); i += 3) {
            const V3 n = cross3(v[f[i + 1]] - v[f[i]], v[f[i + 2]] - v[f[i]]);
            for (int k = 0; k < 3; ++k) acc[f[i + k]] = acc[f[i + k]] + n;
        }
        for (std::size_t i = 0; i < v.size(); ++i) {
            V3 n = unit3(acc[i]);
            if (dot3(n, v[i]) < 0) n = n * -1;
            add(m, v[i], n, c, 0, 0, ao_at(v[i].z), 0);
        }
        m.i = f;
    }
    return m;
}

GcMesh make_leaf() {
    GcMesh m;
    const float c[4]{1, 1, 1, .85f};
    add(m, {0, 0, 0.03f}, {0, 0, 1}, c, 0, 0, 1.0f, 0);
    const int n = 10;
    for (int k = 0; k < n; ++k) {
        const float a = k * 6.283f / n;
        add(m, {0.5f * std::cos(a), 0.22f * std::sin(a) * (1 - 0.3f * std::cos(a)), 0.012f + 0.01f * std::fabs(std::sin(a))}, {0, 0, 1}, c, 0, 0, 0.9f, 0);
    }
    for (int k = 0; k < n; ++k) tri(m, 0, 1 + k, 1 + (k + 1) % n);
    return m;
}
// Far flower: two two-segment blades and the same three heads as five-petal
// fans, without stems (sub-pixel at that size).
GcMesh make_flower(std::uint32_t seed, bool distant = false) {
    GcMesh m = distant ? make_blades(2, 0.08f, seed, 0.0f, {0, 0, 0}, .14f, 2) : make_blades(4, 0.05f, seed, 0.0f, {0, 0, 0}, .14f);
    Rng r(seed + 3);
    for (int k = 0; k < 3; ++k) {
        const float cx = r.r(-0.12f, 0.12f), cy = r.r(-0.12f, 0.12f), cz = r.r(0.75f, 1.05f), rad = r.r(0.13f, 0.18f);
        const auto c = std::uint32_t(m.v.size());
        const float centre[4]{1.0f, 0.9f, 0.45f, 1.0f}, petal[4]{1, 1, 1, 1.0f};
        add(m, {cx, cy, cz + 0.01f}, {0, 0, 1}, centre, 0, 0, 1.15f, cz * cz);
        const int petals = distant ? 5 : 10;
        for (int s = 0; s < petals; ++s) {
            const float a = s * 6.283f / petals, rr = distant ? rad * .85f : rad * (s % 2 ? 0.55f : 1.0f);
            add(m, {cx + std::cos(a) * rr, cy + std::sin(a) * rr, cz}, {0, 0, 1}, petal, 0, 0, 1.1f, cz * cz);
        }
        for (int s = 0; s < petals; ++s) tri(m, c, c + 1 + s, c + 1 + (s + 1) % petals);
        if (!distant) add_prism(m, {{cx * 0.3f, cy * 0.3f, 0}, {cx, cy, cz}}, 0.012f, 0.008f, 3, {0.3f, 0.45f, 0.2f}, 0.0f, false, {});
    }
    return m;
}
// EI-style sedge/reed clump in the shipped reed colours (dark root, yellow-green highlights).
GcMesh make_reeds(std::uint32_t seed, int leaves, int segs = 4, float width_scale = 1) {
    GcMesh m; Rng r(seed);
    const V3 dark{0.07f, 0.13f, 0.015f}, light{0.24f, 0.36f, 0.06f};
    for (int b = 0; b < leaves; ++b) {
        const float a = r.r(0, 6.283f), rad = r.r(0.0f, 0.1f), hgt = r.r(0.55f, 1.0f), lean = r.r(0.3f, 0.95f);
        const float face = a + 1.57f + r.r(-0.3f, 0.3f), w0 = r.r(0.05f, 0.075f);
        const float bx = std::cos(a) * rad, by = std::sin(a) * rad, dx = std::cos(a), dy = std::sin(a), fx = std::cos(face), fy = std::sin(face);
        const auto base = std::uint32_t(m.v.size());
        for (int s = 0; s <= segs; ++s) {
            const float t = float(s) / segs, w = w0 * width_scale * (1 - t * 0.9f) * 0.5f;
            const float cx = bx + dx * lean * t * t * hgt * 0.8f, cy = by + dy * lean * t * t * hgt * 0.8f, cz = hgt * (t - 0.45f * t * t * lean);
            const V3 n{-dx * 0.3f, -dy * 0.3f, 0.95f};
            const float k = std::min(1.0f, t * 1.3f);
            const float col[4]{dark.x + (light.x - dark.x) * k, dark.y + (light.y - dark.y) * k, dark.z + (light.z - dark.z) * k, 0.85f};
            if (s == segs) { add(m, {cx, cy, cz}, n, col, .5f, t, 0.75f + 0.4f * t, t * t * hgt); break; }
            add(m, {cx - fx * w, cy - fy * w, cz}, n, col, 0, t, 0.75f + 0.4f * t, t * t * hgt);
            add(m, {cx + fx * w, cy + fy * w, cz}, n, col, 1, t, 0.75f + 0.4f * t, t * t * hgt);
        }
        for (int s = 0; s < segs - 1; ++s) { const std::uint32_t q = base + s * 2; tri(m, q, q + 1, q + 2); tri(m, q + 1, q + 3, q + 2); }
        const std::uint32_t q = base + (segs - 1) * 2; tri(m, q, q + 1, q + 2);
    }
    return m;
}
// Far cattail: three wide two-segment leaves, three of the stalks with
// three-sided shafts and four-sided heads.
GcMesh make_cattail(std::uint32_t seed, bool distant = false) {
    GcMesh m = distant ? make_reeds(seed + 1, 3, 2, 1.8f) : make_reeds(seed + 1, 5);
    Rng r(seed);
    for (int k = 0; k < (distant ? 3 : 4); ++k) {
        const float x = r.r(-0.08f, 0.08f), y = r.r(-0.08f, 0.08f), h = r.r(0.95f, 1.3f), lx = r.r(-0.08f, 0.08f), ly = r.r(-0.08f, 0.08f);
        if (distant) add_prism(m, {{x, y, 0}, {x + lx, y + ly, h}}, 0.012f, 0.008f, 3, {0.36f, 0.32f, 0.12f}, 0.9f, false, {});
        else add_prism(m, {{x, y, 0}, {x + lx * 0.5f, y + ly * 0.5f, h * 0.5f}, {x + lx, y + ly, h}}, 0.012f, 0.008f, 4, {0.36f, 0.32f, 0.12f}, 0.9f, false, {});
        const float hz = h * r.r(0.72f, 0.8f);
        add_prism(m, {{x + lx * hz / h, y + ly * hz / h, hz}, {x + lx * (hz + 0.17f) / h, y + ly * (hz + 0.17f) / h, hz + 0.17f}},
                  0.034f, 0.03f, distant ? 4 : 6, {0.29f, 0.21f, 0.1f}, 0.95f, true, {0.33f, 0.24f, 0.12f});
    }
    // Stalks bend with the leaves: weight by height like the blades.
    for (auto& v : m.v) if (v.ex[1] == 0) v.ex[1] = std::max(v.p[2], 0.0f) * std::max(v.p[2], 0.0f);
    return m;
}
GcMesh make_shell() {
    GcMesh m;
    const int rings = 4, sectors = 14;
    const float top[4]{0.93f, 0.86f, 0.74f, 0.9f};
    add(m, {0, 0, 0.3f}, {0, 0, 1}, top, 0, 0, 1.05f, 0);
    for (int r = 1; r <= rings; ++r) {
        const float rr = float(r) / rings;
        for (int k = 0; k < sectors; ++k) {
            const float a = 3.14159f * (0.05f + 0.9f * k / (sectors - 1)), rib = 1.0f + 0.06f * std::cos(k * 3.14159f);
            const float x = std::cos(a) * rr * 0.5f * rib, y = std::sin(a) * rr * 0.5f * rib - 0.2f, z = 0.3f * (1 - rr * rr) + 0.01f;
            const float t = rr > 0.9f ? 0.45f : 1.0f - 0.2f * rr; // pale body, darker lip so it reads on sand
            const float c[4]{t, t * 0.84f, t * 0.8f, 1.0f};
            add(m, {x, y, z}, unit3({x, y + 0.2f, 0.5f}), c, 0, 0, 0.8f + 0.25f * (1 - rr), 0);
        }
    }
    for (int k = 0; k + 1 < sectors; ++k) tri(m, 0, 1 + k, 1 + k + 1);
    for (int r = 1; r < rings; ++r)
        for (int k = 0; k + 1 < sectors; ++k) {
            const std::uint32_t a = 1 + (r - 1) * sectors + k, b = a + 1;
            tri(m, a, a + sectors, b); tri(m, b, a + sectors, b + sectors);
        }
    return m;
}
GcMesh make_conch() {
    GcMesh m;
    std::vector<V3> pts;
    for (int k = 0; k <= 10; ++k) {
        const float t = k / 10.0f, a = t * 7.0f;
        pts.push_back({t - 0.5f, 0.08f * (1 - t) * std::cos(a), 0.12f + 0.08f * (1 - t) * std::sin(a)});
    }
    add_prism(m, pts, 0.16f, 0.015f, 8, {0.9f, 0.76f, 0.6f}, 0.9f, true, {0.95f, 0.62f, 0.58f});
    return m;
}
// Beach wrack (mat_wrack): a loose tangle of thin, flat strands lying on the
// sand, mostly along the shoreline (x; the rule yaws it along the shore).
// Each strand meanders on its own curve, tapers to a point and hugs the
// ground, a little higher where it drapes over the others (per-strand layer
// heights keep crossings apart). Colours run from dark olive-brown to paler,
// dried strands. uv as make_seagrass: x across, y t plus 2 per strand.
// 2*segs+1 vertices per strand.
GcMesh make_kelp(std::uint32_t seed) {
    GcMesh m; Rng r(seed);
    const int strands = 8, segs = 6;
    const V3 wet{0.2f, 0.19f, 0.08f}, dried{0.4f, 0.35f, 0.19f};
    for (int s = 0; s < strands; ++s) {
        const float len = r.r(0.45f, 0.95f), w0 = r.r(0.022f, 0.045f), turn = r.r(-2.2f, 2.2f), wobble = r.r(0.15f, 0.4f);
        const float heading = r.r(-0.5f, 0.5f) + (r.f() < 0.5f ? 0.0f : 3.14159f), ph = r.r(0, 6.28f);
        const float tone = r.r(0.8f, 1.15f), dry = r.r(0.0f, 0.6f);
        const float col[4]{(wet.x + (dried.x - wet.x) * dry) * tone, (wet.y + (dried.y - wet.y) * dry) * tone,
                           (wet.z + (dried.z - wet.z) * dry) * tone, 0.9f};
        float x = r.r(-0.3f, 0.3f) - std::cos(heading) * len * 0.5f, y = r.r(-0.15f, 0.15f) - std::sin(heading) * len * 0.5f;
        const float step = len / segs;
        const auto base = std::uint32_t(m.v.size());
        for (int k = 0; k <= segs; ++k) {
            const float t = float(k) / segs, h = heading + turn * (t - 0.5f) + wobble * std::sin(t * 7 + ph);
            const float w = w0 * 0.5f * (1 - 0.8f * std::pow(t, 1.5f)), px = -std::sin(h) * w, py = std::cos(h) * w;
            const float z = 0.004f + 0.003f * s + 0.004f * std::max(0.0f, std::sin(t * 6 + ph));
            const float v = t + 2.0f * s;
            if (k == segs) add(m, {x, y, z}, {0, 0, 1}, col, .5f, v, 0.9f, 0);
            else { add(m, {x - px, y - py, z}, {0, 0, 1}, col, 0, v, 0.9f, 0); add(m, {x + px, y + py, z}, {0, 0, 1}, col, 1, v, 0.9f, 0); }
            x += std::cos(h) * step; y += std::sin(h) * step;
        }
        for (int k = 0; k < segs - 1; ++k) { const std::uint32_t q = base + k * 2; tri(m, q, q + 1, q + 2); tri(m, q + 1, q + 3, q + 2); }
        const std::uint32_t q = base + (segs - 1) * 2; tri(m, q, q + 1, q + 2);
    }
    return m;
}
// Seagrass and kelp strands (mat_strand): fewer, finer ribbons than a grass
// tuft. Each blade tapers to a point, twists about its own axis and curls
// gently sideways as it rises, on a slow arc rather than a straight lean.
// uv.x runs across the blade (the pixel shader's painted midrib, rims and
// wavy alpha-cut edge: gcStrandClip); uv.y is the height t plus 2 per blade
// (that blade's own phase in the pattern). Tip colour varies per blade
// between sea green and olive. 2*segs+1 vertices per blade.
GcMesh make_seagrass(std::uint32_t seed, int blades = 6, int segs = 5, float width_scale = 1) {
    GcMesh m; Rng r(seed);
    const V3 dark{0.1f, 0.22f, 0.09f}, light{0.3f, 0.46f, 0.18f}, olive{0.36f, 0.4f, 0.14f};
    for (int b = 0; b < blades; ++b) {
        const float a = r.r(0, 6.283f), rad = r.r(0.0f, 0.1f), hgt = r.r(0.6f, 1.0f), lean = r.r(0.05f, 0.28f);
        const float w0 = r.r(0.035f, 0.055f), twist = r.r(-1.4f, 1.4f), curl = r.r(0.02f, 0.06f), waves = r.r(1.0f, 2.0f);
        const float phase = r.r(0, 6.283f), hue = r.r(0.0f, 0.6f), tone = r.r(0.85f, 1.12f);
        const float bx = std::cos(a) * rad, by = std::sin(a) * rad, dx = std::cos(a), dy = std::sin(a);
        const V3 tip{(light.x + (olive.x - light.x) * hue) * tone, (light.y + (olive.y - light.y) * hue) * tone,
                     (light.z + (olive.z - light.z) * hue) * tone};
        const auto base = std::uint32_t(m.v.size());
        for (int s = 0; s <= segs; ++s) {
            const float t = float(s) / segs;
            const float w = w0 * width_scale * (1 - 0.8f * std::pow(t, 1.4f)) * 0.5f;
            const float side = curl * hgt * t * std::sin(t * 3.14159f * waves + phase); // sideways curl
            const float arc = lean * hgt * (0.4f * t + 0.6f * t * t);
            const float cx = bx + dx * arc - dy * side, cy = by + dy * arc + dx * side, cz = hgt * t * (1 - 0.15f * lean * t);
            const float face = a + 1.57f + twist * t, fx = std::cos(face), fy = std::sin(face);
            const float col[4]{dark.x + (tip.x - dark.x) * t, dark.y + (tip.y - dark.y) * t, dark.z + (tip.z - dark.z) * t, 0.85f};
            const V3 n = unit3({-dx * 0.3f + fy * 0.25f, -dy * 0.3f - fx * 0.25f, 0.92f});
            const float v = t + 2.0f * b, ao = 0.75f + 0.35f * t, bend = t * t * hgt * 2.5f;
            if (s == segs) { add(m, {cx, cy, cz}, n, col, .5f, v, ao, bend); break; }
            add(m, {cx - fx * w, cy - fy * w, cz}, n, col, 0, v, ao, bend);
            add(m, {cx + fx * w, cy + fy * w, cz}, n, col, 1, v, ao, bend);
        }
        for (int s = 0; s < segs - 1; ++s) { const std::uint32_t q = base + s * 2; tri(m, q, q + 1, q + 2); tri(m, q + 1, q + 3, q + 2); }
        const std::uint32_t q = base + (segs - 1) * 2; tri(m, q, q + 1, q + 2);
    }
    return m;
}
GcMesh make_needles(std::uint32_t seed) {
    GcMesh m; Rng r(seed);
    for (int k = 0; k < 40; ++k) {
        const float cx = r.r(-0.5f, 0.5f), cy = r.r(-0.5f, 0.5f);
        if (cx * cx + cy * cy > 0.25f) continue;
        const float a = r.r(0, 6.28f), len = r.r(0.06f, 0.12f), w = 0.012f, tone = r.r(0.8f, 1.15f);
        const float dx = std::cos(a) * len, dy = std::sin(a) * len, px = -std::sin(a) * w, py = std::cos(a) * w;
        const float col[4]{0.4f * tone, 0.3f * tone, 0.2f * tone, 0.9f};
        const auto b = std::uint32_t(m.v.size());
        const float z = 0.006f + r.r(0, 0.01f);
        add(m, {cx - dx - px, cy - dy - py, z}, {0, 0, 1}, col, 0, 0, 0.9f, 0);
        add(m, {cx - dx + px, cy - dy + py, z}, {0, 0, 1}, col, 0, 0, 0.9f, 0);
        add(m, {cx + dx - px, cy + dy - py, z}, {0, 0, 1}, col, 0, 0, 0.9f, 0);
        add(m, {cx + dx + px, cy + dy + py, z}, {0, 0, 1}, col, 0, 0, 0.9f, 0);
        tri(m, b, b + 1, b + 2); tri(m, b + 1, b + 3, b + 2);
    }
    return m;
}

GcMesh make_cone() {
    GcMesh m;
    // Overlapping scale rings on a small fallen cone, bark-bound like wood.
    for (unsigned ring = 0; ring < 7; ++ring) {
        const float x = -.45f + ring * .13f;
        const float radius = .23f * std::sin((ring + .5f) * 3.14159f / 7);
        std::vector<V3> pts{{x,0,.2f},{x+.12f,0,.2f}};
        add_prism(m,pts,radius,radius*.7f,8,{.42f,.3f,.18f},.9f,false,{});
    }
    return m;
}

// The Suslanger plants (desert_plants_mesh.h, Tools/export-desert-plants.py):
// one exported vertex. Kind 5 cards carry their art in the uv's integer parts:
// x the atlas (+8 no alpha cut), y the art's saturation in hundredths
// (gcPlantTexel); the procedural grasses keep a plain uv.
GcVertex desert_plant_vertex(const std::uint32_t* w) {
    const auto s16 = [](std::uint32_t x) { return float(std::int16_t(std::uint16_t(x & 0xffffu))); };
    const auto s8 = [](std::uint32_t x) { return float(std::int8_t(std::uint8_t(x & 0xffu))) / 127.f; };
    GcVertex v{};
    v.p[0] = s16(w[0]) / 16384.f; v.p[1] = s16(w[0] >> 16) / 16384.f; v.p[2] = s16(w[1]) / 16384.f;
    v.n[0] = s8(w[1] >> 16); v.n[1] = s8(w[1] >> 24); v.n[2] = s8(w[2]);
    v.ex[0] = float((w[2] >> 8) & 255u) / 128.f; v.ex[1] = float((w[2] >> 16) & 255u) / 255.f;
    for (unsigned c = 0; c < 4; ++c) v.c[c] = float((w[3] >> (c * 8)) & 255u) / 128.f;
    const float u = float(w[4] & 0xffffu) / 65535.f, t = float(w[4] >> 16) / 65535.f;
    const std::uint32_t art = w[5] & 255u, saturation = (w[5] >> 8) & 255u;
    if (art == 7) { v.uv[0] = u; v.uv[1] = t; }
    else { v.uv[0] = std::min(u, .9995f) + float(art); v.uv[1] = std::min(t, .9995f) + float(saturation); }
    return v;
}
// Hosted pools draw chunks: every hosted pool's mesh is a run
// of kHostedChunk identity indices, and gcHostedCS appends one instance a
// chunk of the placement's level (its index base advanced a chunk each), so
// a placement costs its own model's indices rounded up to a chunk, not its
// kind's largest model (dead vines: up to 433k indices a placement).
constexpr std::uint32_t kHostedChunk = 3072;
std::uint32_t hosted_chunks(std::size_t indices) noexcept { return std::uint32_t((indices + kHostedChunk - 1) / kHostedChunk); }
// A hosted kind's farthest vertex from its models' origins (mesh units).
float hosted_kind_radius(unsigned kind) noexcept {
    float radius = 0;
    std::vector<std::uint32_t> words;
    if (const HostedPlantData* data = hosted_plant_data())
        for (const auto& model : data->models) {
            if (model.kind != kind || !hosted_read_vertices(*data, model, words)) continue;
            for (std::uint32_t v = 0; v < model.vertices; ++v) {
                const GcVertex vertex = desert_plant_vertex(&words[std::size_t(v) * 6]);
                radius = std::max(radius, std::sqrt(vertex.p[0] * vertex.p[0] + vertex.p[1] * vertex.p[1] + vertex.p[2] * vertex.p[2]));
            }
        }
    return radius;
}
// A hosted pool's farthest vertex (mesh units): its kind's, or a tier pool's kinds' largest.
float hosted_mesh_radius(unsigned mesh) noexcept {
    if (mesh < gm_hosted_kinds_end) return hosted_kind_radius(mesh - gm_first_hosted);
    if (mesh == gm_hosted_dead_lod) return hosted_kind_radius(0);
    float radius = 0;
    for (unsigned k = 1; k < std::size(kHostedKinds); ++k) radius = std::max(radius, hosted_kind_radius(k));
    return radius;
}
// The hosted pools' meshes: no vertices, a run of identity indices each
// (GC_HOSTED_VS pulls the model's index and vertex): the kinds' and the tiers'.
void add_hosted_plants(std::array<GcMesh, gm_count>& meshes) {
    if (!hosted_plant_data()) return;
    for (unsigned mesh = gm_first_hosted; mesh < gm_count; ++mesh)
        for (std::uint32_t i = 0; i < kHostedChunk; ++i) meshes[mesh].i.push_back(i);
}
// The map's hosted buffers from a frame's records: each used model's vertices
// (the desert plants' vertex words), then each rebound placement's own copy;
// per used model its kind's run of indices (into the vertices, padded with
// repeats of its first: degenerate triangles); the hosts' GPU records.
struct HostedUpload {
    std::vector<GcVertex> vertices; std::vector<std::uint32_t> indices; std::vector<HostedPlantGpu> records;
    std::vector<std::uint32_t> textures; // the used models' textures (HostedTextureRecord index), stacked top to bottom
    std::uint32_t rebound_records = 0, rebound_copies = 0; // placements with a rebound shape, and the vertex copies they share
    std::uint32_t mid_models = 0, far_models = 0; // models with a mid and a far LOD tier
    // Records only: every model, texture and rebound shape of these
    // records is in the buffers the map already has (HostedKept), so
    // vertices, indices and textures are empty and those buffers stay.
    bool records_only = false;
    std::uint64_t vertex_count = 0, index_count = 0; std::uint32_t texture_rows = 0; // of the map's buffers
};
// What the map's hosted vertex, index and texture buffers hold, by the last
// whole upload: per model its place, per rebound shape (its model, length and
// a hash of its positions and normals) its vertex copy. A later change of
// the records alone (a host moved, came or went, with models and shapes the
// buffers hold) uploads the records and nothing else: the whole upload read
// every model again, built 190 k vertices and restacked the textures for one
// changed record, in play (a 53 ms upload, a 64 ms frame on the laptop soak).
struct HostedKept {
    bool valid = false;
    struct Slot { std::uint32_t first_vertex = 0, first_index = 0; std::array<std::uint32_t, 3> chunks{}; std::array<std::uint32_t, 2> tier_base{}; };
    std::unordered_map<std::uint32_t, Slot> models;
    std::map<std::array<std::uint64_t, 2>, std::uint32_t> rebound;
    std::uint64_t vertex_count = 0, index_count = 0; std::uint32_t texture_rows = 0, mid_models = 0, far_models = 0;
};
HostedKept g_hosted_kept;
std::array<std::uint64_t, 2> hosted_rebound_key(std::uint32_t model, std::uint32_t vertices, const float* shape) noexcept {
    std::uint64_t hash = 0x9e3779b97f4a7c15ull;
    for (std::size_t i = 0; i < std::size_t(vertices) * 4; ++i) {   // two floats a step
        std::uint64_t word; std::memcpy(&word, shape + i * 2, 8);
        hash = (hash ^ word) * 0xff51afd7ed558ccdull; hash ^= hash >> 32;
    }
    return {std::uint64_t(model) << 32 | vertices, hash};
}
// The map's hosted textures as one DXT1 texture: the textures share a width
// and mip count, each keeps its own height (moss atlases of large hosts are
// taller: the same texel density). They fill columns top to bottom, a new
// column when the next would pass the API's 16384 texel limit; at[k] is the
// k-th texture's top-left texel.
bool hosted_stack_layout(const std::vector<std::uint32_t>& used, std::vector<std::array<UINT, 2>>& at, UINT& width, UINT& height) {
    const HostedPlantData* data = hosted_plant_data();
    at.clear(); width = height = 0;
    if (!data || used.empty()) return false;
    constexpr UINT kMax = 16384;
    const UINT column = data->textures[used.front()].width;
    UINT x = 0, y = 0;
    for (const auto t : used) {
        const auto& r = data->textures[t];
        if (r.width != column || r.height > kMax) return false;
        if (y + r.height > kMax) { x += column; y = 0; }
        at.push_back({x, y}); y += r.height;
        width = (std::max)(width, x + column); height = (std::max)(height, y);
    }
    return width <= kMax;
}
bool stack_hosted_textures(const std::vector<std::uint32_t>& used, std::vector<std::vector<std::uint8_t>>& levels,
                           UINT& width, UINT& height, UINT& mips) {
    levels.clear();
    const HostedPlantData* data = hosted_plant_data();
    std::vector<std::array<UINT, 2>> at;
    if (!data || !hosted_stack_layout(used, at, width, height)) return false;
    mips = data->textures[used.front()].mips;
    for (const auto t : used) if (data->textures[t].mips != mips) return false;
    std::vector<std::vector<std::uint8_t>> chains(used.size());
    for (std::size_t s = 0; s < used.size(); ++s)
        if (!hosted_read_texture(*data, data->textures[used[s]], chains[s])) return false;
    const auto blocks = [](UINT texels, UINT l) { return (std::max)(1u, (texels >> l) / 4); };
    for (UINT level = 0; level < mips; ++level) {
        const UINT bw = blocks(width, level), bh = blocks(height, level);
        std::vector<std::uint8_t> bytes(std::size_t(bw) * bh * 8, 0);
        for (std::size_t s = 0; s < used.size(); ++s) {
            const auto& t = data->textures[used[s]];
            std::size_t offset = 0;
            for (UINT l = 0; l < level; ++l) offset += std::size_t(blocks(t.width, l)) * blocks(t.height, l) * 8;
            const UINT tw = blocks(t.width, level), th = blocks(t.height, level), bx = (at[s][0] >> level) / 4, by = (at[s][1] >> level) / 4;
            for (UINT row = 0; row < th; ++row)
                std::memcpy(bytes.data() + (std::size_t(by + row) * bw + bx) * 8, chains[s].data() + offset + std::size_t(row) * tw * 8, std::size_t(tw) * 8);
        }
        levels.push_back(std::move(bytes));
    }
    return true;
}
// Hosted plant LOD tiers: per model its mid and far reduced
// levels (simplify_mesh_levels, the static objects' simplifier core) as the
// model's local vertex indices, and their largest deviation in mesh units.
// Built once per model when a map first uploads it (the upload repeats while
// hosts stream in), released with the map's hosted buffers.
struct HostedTiers { std::vector<std::uint32_t> level[2]; float error[2]{}; };
std::unordered_map<std::uint32_t, HostedTiers> g_hosted_tiers;
struct HostedTierCost { double ms = 0; std::uint64_t bytes = 0; unsigned models = 0; };
HostedTierCost g_hosted_tier_cost;
void release_hosted_tiers() noexcept { g_hosted_tiers.clear(); g_hosted_tier_cost = {}; g_hosted_kept = {}; }
const HostedTiers& hosted_tiers(std::uint32_t m, const HostedModelRecord& model, const GcVertex* vertices,
                                const std::vector<std::uint32_t>& local) {
    auto [found, fresh] = g_hosted_tiers.try_emplace(m);
    HostedTiers& tiers = found->second;
    if (!fresh) return tiers;
    const auto started = std::chrono::steady_clock::now();
    // Alpha-tested cards (art 5: the moss and lichen cards' own atlases) keep
    // every triangle in every tier: their coverage lives in the texture, which
    // the simplifier's error does not see (the laptop preview of 2af8157d lost
    // most of the pedestal's moss in the mid tier). Only the solid geometry
    // (cushions, rosettes, vine stems, leaves) is reduced.
    std::vector<std::uint32_t> cards, rest;
    for (std::size_t t = 0; t + 2 < local.size(); t += 3) {
        bool card = false;
        for (unsigned c = 0; c < 3; ++c) card |= (std::uint32_t(vertices[local[t + c]].uv[0]) & 7u) == 5u;
        (card ? cards : rest).insert((card ? cards : rest).end(), local.begin() + std::ptrdiff_t(t), local.begin() + std::ptrdiff_t(t + 3));
    }
    // Weld equal vertices so the simplifier sees connected surfaces; UV seams
    // and open edges stay locked.
    std::vector<float> stream(std::size_t(model.vertices) * 8);
    for (std::uint32_t v = 0; v < model.vertices; ++v) {
        float* x = &stream[std::size_t(v) * 8];
        std::copy(vertices[v].p, vertices[v].p + 3, x); std::copy(vertices[v].n, vertices[v].n + 3, x + 3);
        x[6] = vertices[v].uv[0]; x[7] = vertices[v].uv[1];
    }
    std::vector<unsigned> remap(model.vertices);
    std::unordered_map<std::string, unsigned> same;   // a vertex's exact bytes -> its welded id
    same.reserve(model.vertices);
    for (std::uint32_t v = 0; v < model.vertices; ++v)
        remap[v] = same.try_emplace(std::string(reinterpret_cast<const char*>(&stream[std::size_t(v) * 8]), sizeof(float) * 8),
                                    unsigned(same.size())).first->second;
    const std::size_t unique = same.size();
    std::vector<float> positions(unique * 3), attributes(unique * 5);
    std::vector<std::uint32_t> original(unique, UINT32_MAX), welded(local.size());
    for (std::uint32_t v = 0; v < model.vertices; ++v) {
        const unsigned u = remap[v];
        if (u >= unique || original[u] != UINT32_MAX) continue;
        original[u] = v;
        const float* x = &stream[std::size_t(v) * 8];
        std::copy(x, x + 3, &positions[std::size_t(u) * 3]); std::copy(x + 3, x + 8, &attributes[std::size_t(u) * 5]);
    }
    welded.resize(rest.size());
    for (std::size_t i = 0; i < rest.size(); ++i) welded[i] = remap[rest[i]];
    NativeMeshLods lods;
    if (unique && !welded.empty() && simplify_mesh_levels(positions.data(), unique, attributes.data(), welded.data(), welded.size(),
                                                          meshopt_simplifyScale(positions.data(), unique, 12), lods,
                                                          false)) { // vine ribbons lie wholly on open borders
        // mid: the first reduced level; far: the coarsest one (when it is another)
        const int chosen[2] = {0, lods.levels > 1 ? int(lods.levels) - 1 : -1};
        for (unsigned t = 0; t < 2; ++t) {
            if (chosen[t] < 0) continue;
            tiers.level[t] = cards;
            for (const std::uint32_t u : lods.indices[chosen[t]]) tiers.level[t].push_back(original[u]);
            tiers.error[t] = lods.error[chosen[t]];
            g_hosted_tier_cost.bytes += tiers.level[t].size() * sizeof(std::uint32_t);
        }
    }
    g_hosted_tier_cost.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    ++g_hosted_tier_cost.models;
    return tiers;
}
// Hosted plants report each stage once a change (host.log): what the upload
// carries per kind, and per hosted mesh the instances the GPU kept in view
// (the demand readback), so a missing kind names its first empty stage.
void log_hosted_upload(const HostedUpload& up) {
    std::array<unsigned, gm_count - gm_first_hosted> kinds{};
    for (const auto& g : up.records) if (hosted_mesh(g.kind_mesh)) ++kinds[g.kind_mesh - gm_first_hosted];
    std::string text = std::to_string(up.records.size()) + " records, " + std::to_string(up.vertex_count) + " vertices, " +
        std::to_string(up.texture_rows) + " texture rows, " + std::to_string(up.rebound_records) + " rebound placements in " +
        std::to_string(up.rebound_copies) + " shared copies; per kind";
    for (unsigned k = 0; k < std::size(kHostedKinds); ++k) text += ' ' + std::to_string(kinds[k]);
    text += up.records_only ? "; records only, the vertex, index and texture buffers kept" : "; whole upload";
    bridge_append_probe_event("hosted_plants_uploaded", text.c_str());
    // LOD tiers: what building them cost this map so far (CPU
    // time, the kept tier lists) and this upload's index buffer (every level
    // in whole chunks).
    char lod[256];
    std::snprintf(lod, sizeof(lod), "tiers built for %u models in %.1f ms, %llu KB kept; this upload: %u models with a mid tier, "
                  "%u with a far tier, index buffer %llu KB",
                  g_hosted_tier_cost.models, g_hosted_tier_cost.ms, (unsigned long long)(g_hosted_tier_cost.bytes / 1024),
                  up.mid_models, up.far_models, (unsigned long long)(up.index_count * 4 / 1024));
    bridge_append_probe_event("hosted_plants_lod", lod);
}
void log_hosted_demand(const std::uint32_t* demand) {
    static std::array<std::uint32_t, gm_count - gm_first_hosted> logged{};
    bool changed = false;
    for (unsigned k = 0; k < logged.size(); ++k) {
        const std::uint32_t d = demand[gm_first_hosted + k];
        changed |= (d == 0) != (logged[k] == 0) || d > logged[k] * 2 + 8 || d * 2 + 8 < logged[k];
    }
    if (!changed) return;
    std::string text = "instances kept in view per hosted kind:";
    for (unsigned k = 0; k < logged.size(); ++k) { logged[k] = demand[gm_first_hosted + k]; text += ' ' + std::to_string(logged[k]); }
    bridge_append_probe_event("hosted_plants_drawn", text.c_str());
}
// buffers_live: the map's hosted vertex and index buffers exist; art_live: its
// stacked texture does. Without them the upload is whole.
bool build_hosted_upload(const HostedPlantFrame& frame, HostedUpload& out, bool buffers_live, bool art_live) {
    out = {};
    const HostedPlantData* data = hosted_plant_data();
    if (!data) return false;
    {   // The host models this map's records stand on: per host and kind one root, logged when that set changes (not the counts).
        std::map<std::string, std::pair<unsigned, const HostedPlantRecord*>> per;
        for (const auto& record : frame.records) {
            const auto& model = data->models[record.model];
            if (model.host >= data->hosts.size()) continue;
            const char* host = data->hosts[model.host].model;
            auto& slot = per[std::string(host, strnlen(host, sizeof(data->hosts[model.host].model))) + "/" + std::to_string(model.kind)];
            if (!slot.first++) slot.second = &record;
        }
        std::string text;
        for (const auto& [name, slot] : per) {
            text += (text.empty() ? "" : " ") + name;
        }
        static std::string logged;
        if (!text.empty() && text != logged) {
            logged = text; std::string line;
            for (const auto& [name, slot] : per) {
                char one[96]; std::snprintf(one, sizeof(one), "%s%s x%u at %.1f %.1f", line.empty() ? "" : "; ", name.c_str(), slot.first,
                                            slot.second->root[0], slot.second->root[1]);
                line += one;
            }
            bridge_append_probe_event("hosted_plants_hosts", line.c_str());
        }
    }
    std::vector<std::uint32_t> first_vertex(data->models.size(), UINT32_MAX), first_index(data->models.size(), 0);
    std::vector<std::array<std::uint32_t, 2>> tier_base(data->models.size(), std::array<std::uint32_t, 2>{});
    std::vector<std::array<std::uint32_t, 3>> chunks(data->models.size(), std::array<std::uint32_t, 3>{}); // per level
    auto& kept = g_hosted_kept;
    std::unordered_map<std::uint32_t, std::array<std::uint64_t, 2>> rebound_key; // frame.rebound offset -> its shape's key
    const auto key_of = [&](const HostedPlantRecord& record) -> const std::array<std::uint64_t, 2>* {
        const auto& model = data->models[record.model];
        if (std::size_t(record.rebound - 1) + model.vertices > frame.rebound.size() / 8) return nullptr;
        auto [found, fresh] = rebound_key.try_emplace(record.rebound);
        if (fresh) found->second = hosted_rebound_key(record.model, model.vertices, &frame.rebound[std::size_t(record.rebound - 1) * 8]);
        return &found->second;
    };
    bool reuse = kept.valid && buffers_live && (art_live || !kept.texture_rows);
    for (std::size_t r = 0; reuse && r < frame.records.size(); ++r) {
        const auto& record = frame.records[r];
        reuse = kept.models.count(record.model) != 0;
        if (reuse && record.rebound) { const auto* key = key_of(record); reuse = key && kept.rebound.count(*key) != 0; }
    }
    if (reuse) {
        for (const auto& [m, slot] : kept.models) {
            first_vertex[m] = slot.first_vertex; first_index[m] = slot.first_index; chunks[m] = slot.chunks; tier_base[m] = slot.tier_base;
        }
        out.records_only = true; out.mid_models = kept.mid_models; out.far_models = kept.far_models;
    } else kept = {};
    // The textures these hosts' models use: the stack's rows (models may share one:
    // the Gipat light moss draws its full moss's cards).
    std::uint32_t rows = 0;
    std::vector<std::uint32_t> texture_slot(data->textures.size() + 1, UINT32_MAX), order;
    for (const auto& record : frame.records) {
        const std::uint32_t t = data->models[record.model].texture;
        if (t && texture_slot[t] == UINT32_MAX) { texture_slot[t] = rows++; order.push_back(t - 1); }
    }
    std::vector<std::array<UINT, 2>> at; UINT stack_width = 0, stack_height = 0;
    if (!order.empty() && !hosted_stack_layout(order, at, stack_width, stack_height)) {
        bridge_append_probe_event("hosted_plants_omitted", "hosted model textures of different widths or too large to stack; the hosted plants are not drawn");
        return false;
    }
    for (const auto& record : frame.records) {
        const std::uint32_t m = record.model;
        if (first_vertex[m] != UINT32_MAX) continue; // (records only: every model has its place)
        const auto& model = data->models[m];
        first_vertex[m] = std::uint32_t(out.vertices.size()); first_index[m] = std::uint32_t(out.indices.size());
        std::uint32_t slot = UINT32_MAX;
        if (model.texture) {
            const auto& texture = data->textures[model.texture - 1];
            const auto& first = out.textures.empty() ? texture : data->textures[out.textures.front()];
            if (texture.width != first.width || texture.mips != first.mips) {
                bridge_append_probe_event("hosted_plants_omitted", "hosted model textures of different sizes; the hosted plants are not drawn");
                return false;
            }
            slot = texture_slot[model.texture];
            if (slot == out.textures.size()) out.textures.push_back(model.texture - 1);
        }
        std::vector<std::uint32_t> words, local;
        if (!hosted_read_vertices(*data, model, words) || !hosted_read_indices(*data, model, local)) return false;
        for (std::uint32_t v = 0; v < model.vertices; ++v) {
            GcVertex vertex = desert_plant_vertex(&words[std::size_t(v) * 6]);
            if (slot != UINT32_MAX && (std::uint32_t(vertex.uv[0]) & 7u) == 5u) { // art 5: its texture's place in the stack (frac of u and v; their integer parts are the art and the saturation)
                const auto& r = data->textures[model.texture - 1];
                const float wu = std::floor(vertex.uv[0]), wv = std::floor(vertex.uv[1]);
                vertex.uv[0] = wu + std::min((float(at[slot][0]) + (vertex.uv[0] - wu) * float(r.width)) / float(stack_width), .9995f);
                vertex.uv[1] = wv + std::min((float(at[slot][1]) + (vertex.uv[1] - wv) * float(r.height)) / float(stack_height), .9995f);
            }
            out.vertices.push_back(vertex);
        }
        // Each level fills whole chunks (kHostedChunk); the last chunk's rest is
        // padding: whole triangles of kHostedPadIndex, which the vertex stages
        // drop at once (gcHostedPad).
        const auto put = [&](const std::uint32_t* list, std::size_t count) {
            const std::uint32_t n = hosted_chunks(count);
            for (std::size_t i = 0; i < std::size_t(n) * kHostedChunk; ++i)
                out.indices.push_back(i < count ? first_vertex[m] + list[i] : kHostedPadIndex);
            return n;
        };
        chunks[m][0] = put(local.data(), model.indices);
        // Its LOD tiers.
        const HostedTiers& tiers = hosted_tiers(m, model, &out.vertices[first_vertex[m]], local);
        for (unsigned t = 0; t < 2; ++t) {
            if (tiers.level[t].empty()) continue;
            tier_base[m][t] = 1 + std::uint32_t(out.indices.size());
            chunks[m][t + 1] = put(tiers.level[t].data(), tiers.level[t].size());
            ++(t ? out.far_models : out.mid_models);
        }
        kept.models[m] = {first_vertex[m], first_index[m], chunks[m], tier_base[m]};
    }
    std::unordered_map<std::uint32_t, std::uint32_t> rebound_copy; // frame.rebound offset -> its vertex copy
    for (const auto& record : frame.records) {
        const auto& model = data->models[record.model];
        HostedPlantGpu g{};
        std::copy(std::begin(record.root), std::end(record.root), g.root);
        std::copy(std::begin(record.frame), std::end(record.frame), g.frame);
        std::copy(std::begin(record.up), std::end(record.up), g.up);
        std::copy(std::begin(record.bounds), std::end(record.bounds), g.bounds);
        g.index_base = 1 + first_index[record.model];
        g.kind_mesh = gm_first_hosted + model.kind; g.hash = record.hash;
        g.pad[0] = kHostedKinds[model.kind].shade == hs_vines ? 1u : 0u; // green vines: only beside grass (gcHostedCS)
        g.mid_mesh = hosted_tier_mesh(model.kind, 1); g.far_mesh = hosted_tier_mesh(model.kind, 2);
        g.pad[1] = chunks[record.model][0]; g.pad[2] = chunks[record.model][1] | chunks[record.model][2] << 16; // chunks a level
        if (const auto t = g_hosted_tiers.find(record.model); t != g_hosted_tiers.end()) {
            g.mid_base = tier_base[record.model][0]; g.far_base = tier_base[record.model][1];
            std::memcpy(&g.mid_error, &t->second.error[0], 4); std::memcpy(&g.far_error, &t->second.error[1], 4);
        }
        if (record.rebound) {
            // The rebound shape's copy: the model's vertices with the rebound positions and
            // normals, one copy for every record sharing that rebind (the same posed shape).
            const auto* key = key_of(record);
            if (!key) return false; // a rebound shape shorter than its model
            auto [found, fresh] = rebound_copy.emplace(record.rebound, std::uint32_t(out.vertices.size()));
            if (fresh && out.records_only) found->second = kept.rebound.at(*key);
            else if (fresh && !kept.rebound.emplace(*key, found->second).second) found->second = kept.rebound.at(*key); // the same shape again: its copy
            else if (fresh)
                for (std::uint32_t v = 0; v < model.vertices; ++v) {
                    GcVertex vertex = out.vertices[first_vertex[record.model] + v];
                    const float* pn = &frame.rebound[(std::size_t(record.rebound - 1) + v) * 8];
                    std::copy(pn, pn + 3, vertex.p); std::copy(pn + 4, pn + 7, vertex.n);
                    out.vertices.push_back(vertex);
                }
            g.vertex_delta = found->second - first_vertex[record.model];
            ++out.rebound_records; out.rebound_copies += fresh ? 1u : 0u;
        }
        out.records.push_back(g);
    }
    if (!out.records_only) {
        kept.vertex_count = out.vertices.size(); kept.index_count = out.indices.size(); kept.texture_rows = std::uint32_t(out.textures.size());
        kept.mid_models = out.mid_models; kept.far_models = out.far_models; kept.valid = true;
    }
    out.vertex_count = kept.vertex_count; out.index_count = kept.index_count; out.texture_rows = kept.texture_rows;
    return true;
}
// The cave lichen colonies (kCaveColonyKind models, in order), in metres.
void add_cave_lichen(std::array<GcMesh, gm_count>& meshes) {
    const HostedPlantData* data = hosted_plant_data();
    if (!data) return;
    unsigned next = gm_cave_lichen_gipat_a;
    std::vector<std::uint32_t> words, local;
    for (const auto& model : data->models) {
        if (model.kind != kCaveColonyKind || next > gm_cave_lichen_desert_b) continue;
        GcMesh& m = meshes[next++];
        if (!hosted_read_vertices(*data, model, words) || !hosted_read_indices(*data, model, local)) continue;
        for (std::uint32_t v = 0; v < model.vertices; ++v) {
            GcVertex vertex = desert_plant_vertex(&words[std::size_t(v) * 6]);
            for (float& c : vertex.p) c *= model.scale;
            m.v.push_back(vertex);
        }
        m.i.assign(local.begin(), local.end());
    }
}
// The cave colonies' shared art (the first colony's texture), its DXT1 levels.
bool cave_lichen_art(UINT& width, UINT& height, std::vector<std::vector<std::uint8_t>>& levels) {
    levels.clear();
    const HostedPlantData* data = hosted_plant_data();
    if (!data) return false;
    for (const auto& model : data->models) {
        if (model.kind != kCaveColonyKind || !model.texture) continue;
        const auto& texture = data->textures[model.texture - 1];
        std::vector<std::uint8_t> chain;
        if (!hosted_read_texture(*data, texture, chain)) return false;
        width = texture.width; height = texture.height;
        std::size_t offset = 0;
        for (UINT level = 0; level < texture.mips; ++level) {
            const std::size_t bytes = std::size_t(std::max(1u, (width >> level) / 4)) * 8 * std::max(1u, (height >> level) / 4);
            levels.emplace_back(chain.begin() + offset, chain.begin() + offset + bytes); offset += bytes;
        }
        return true;
    }
    return false;
}
// Meshes drawn with the hosted pixel programs (art 5 and 6): the hosted kinds and the cave colonies.
constexpr bool art_mesh(unsigned mesh) noexcept {
    return hosted_mesh(mesh) || (mesh >= gm_cave_lichen_gipat_a && mesh <= gm_cave_lichen_desert_b);
}
// Every plant mesh.
void add_desert_plants(std::array<GcMesh, gm_count>& meshes) {
    namespace dp = desert_plants;
    static_assert(gm_cave_lichen_gipat_a - gm_thorn_bush == std::size(dp::kPlantMeshes), "the plant meshes follow the exported table");
    for (unsigned k = 0; k < std::size(dp::kPlantMeshes); ++k) {
        const unsigned mesh = gm_thorn_bush + k;
        GcMesh& m = meshes[mesh];
        const auto& range = dp::kPlantMeshes[k];
        const auto base = std::uint32_t(m.v.size());
        for (std::uint32_t v = 0; v < range.vertices; ++v)
            m.v.push_back(desert_plant_vertex(&dp::kPlantVertexWords[std::size_t(range.first_vertex + v) * 6]));
        for (std::uint32_t i = 0; i < range.indices; ++i) m.i.push_back(base + dp::kPlantIndices[range.first_index + i]);
    }
}

std::array<GcMesh, gm_count> build_meshes() {
    std::array<GcMesh, gm_count> meshes{make_blades(9, 0.12f, 11, 0.3f, {0.92f, 0.9f, 0.5f}), make_flower(17),
            make_ico(5, 0.18f, 0.55f, false, {0.5f, 0.48f, 0.45f}, 0.55f), make_ico(9, 0.28f, 0.62f, true, {0.52f, 0.5f, 0.47f}, 0.5f),
            make_twig(3), make_twig_fork(5), make_twig_broken(), make_leaf(), make_needles(81), make_log(), make_dead_bush(51),
            make_reeds(31, 11), make_cattail(41), make_mound(21), make_shell(), make_conch(), make_kelp(61), make_seagrass(71),
            make_blades(4, 0.2f, 13, 0.3f, {0.92f, 0.9f, 0.5f}, .34f, 2), make_cone(),
            make_cave_patch(),make_cave_fern(),make_cave_roots(),make_cave_mushrooms(),make_cave_slab(),
            make_cave_bones(),make_cave_web(),make_cave_crystals(),make_cave_slab(true),make_cave_skull(),
            make_flower(17, true), make_reeds(31, 5, 2, 2.2f), make_cattail(41, true), make_seagrass(71, 4, 2, 1.8f)};
    add_desert_plants(meshes);
    add_cave_lichen(meshes);
    add_hosted_plants(meshes);
    return meshes;
}

struct GroundCoverConstants {
    float clip[16];
    float planes[6][4];
    float eye[4], window[4], grid[4], quality[4], wind[4], switches[4];
    float fog_range[4], fog_control[4], fog_color[4], bark_rect[4], end_rect[4], stone_rect[4];
    float view[4], wind2[4], trail_window[4], trail_step[4], object_window[4];
    float fog_seam[4], fog_curve[4], fog_span_lo[4], fog_span_hi[4], origin[4];
    std::uint32_t capacity[kGcMeshRows * 4], base[kGcMeshRows * 4];
    float fog_piece_info[4], fog_pieces[kNeighbourFogPieces][4];
    std::uint32_t snow_materials[4];
    float snow_window[4], snow_step[4];
    std::uint32_t snow_tiles[4], snow_write[4];
    std::uint32_t pass[4];
    std::uint32_t stage[4]; // placement: candidate and survivor capacity, jobs per class, window rows
    std::uint32_t round[4]; // placement: round split (candidate capacity less the largest cell)
    float shelter[3][4];    // soft shelter map rows (gcShelterRow); row 0 w 1 while bound
    float far_thin[4];      // screen-size thinning of the far LOD (gcFarThin)
};
static_assert(sizeof(GroundCoverConstants) % 16 == 0);
struct GcInstanceGpu { float root[4]; std::uint32_t shape[4], color[4], extra[4]; };
static_assert(sizeof(GcInstanceGpu) == 64);

HRESULT make_buffer(ID3D11Device* device, UINT bytes, UINT bind, UINT misc, UINT stride, const void* data,
                    ComPtr<ID3D11Buffer>& buffer, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
    D3D11_BUFFER_DESC d{}; d.ByteWidth = bytes; d.BindFlags = bind; d.MiscFlags = misc; d.StructureByteStride = stride;
    d.Usage = usage; d.CPUAccessFlags = cpu;
    D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    return device->CreateBuffer(&d, data ? &initial : nullptr, &buffer);
}
HRESULT make_structured_srv(ID3D11Device* device, ID3D11Buffer* buffer, UINT count, ComPtr<ID3D11ShaderResourceView>& srv) {
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_UNKNOWN; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    v.Buffer.NumElements = count;
    return device->CreateShaderResourceView(buffer, &v, &srv);
}
HRESULT make_raw_uav(ID3D11Device* device, ID3D11Buffer* buffer, UINT bytes, ComPtr<ID3D11UnorderedAccessView>& uav) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_R32_TYPELESS; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = bytes / 4; u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    return device->CreateUnorderedAccessView(buffer, &u, &uav);
}
HRESULT make_texture(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, UINT mips, UINT bind, UINT misc,
                     ComPtr<ID3D11Texture2D>& texture) {
    D3D11_TEXTURE2D_DESC d{}; d.Width = width; d.Height = height; d.MipLevels = mips; d.ArraySize = 1; d.Format = format;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind; d.MiscFlags = misc;
    return device->CreateTexture2D(&d, nullptr, &texture);
}
UINT dispatch_groups(UINT count, UINT size) { return (count + size - 1) / size; }

// The sea mask (ground_cover_sea_mask) lives in liquid_surf.h, shared with the sea surf field.
// A map whose open water is a lake (water_lake_maps: Suslanger's bay, user
// 2026-11-20) has no sea for ground cover either: lake-shore cover, no sea habitat.

HRESULT make_sea_srv(ID3D11Device* device, const std::vector<std::uint8_t>& area, UINT tiles_x, UINT tiles_y, bool takes_sea,
                     ComPtr<ID3D11ShaderResourceView>& srv) {
    try {
        const std::vector<std::uint8_t> mask = takes_sea ? ground_cover_sea_mask(area, tiles_x, tiles_y) : std::vector<std::uint8_t>(std::size_t(tiles_x) * tiles_y, 0);
        D3D11_TEXTURE2D_DESC d{}; d.Width = tiles_x; d.Height = tiles_y; d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initial{mask.data(), tiles_x, 0};
        ComPtr<ID3D11Texture2D> texture;
        HRESULT hr = device->CreateTexture2D(&d, &initial, &texture);
        return FAILED(hr) ? hr : device->CreateShaderResourceView(texture.Get(), nullptr, &srv);
    } catch (...) { return E_OUTOFMEMORY; }
}
// An immutable texture with its initial data (the per-tile and per-vertex grids).
HRESULT make_grid_srv(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, const void* data, UINT pitch,
                      ComPtr<ID3D11ShaderResourceView>& srv) {
    D3D11_TEXTURE2D_DESC d{}; d.Width = width; d.Height = height; d.MipLevels = d.ArraySize = 1; d.Format = format;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initial{data, pitch, 0};
    ComPtr<ID3D11Texture2D> texture;
    HRESULT hr = device->CreateTexture2D(&d, &initial, &texture);
    return FAILED(hr) ? hr : device->CreateShaderResourceView(texture.Get(), nullptr, &srv);
}

std::string lower_name(std::string name) {
    for (char& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return name;
}
} // namespace


namespace {
// The mesh table's sizes and the ids the placement shader names, from the
// enum itself: the shader arrays always match GroundCoverConstants.
std::string ground_cover_mesh_defines() {
    const std::pair<const char*, unsigned> sizes[]{
        {"GC_MESH_ROWS", kGcMeshRows}, {"GC_CULL_ROWS", kGcCullRows}, {"GC_RULE_WORDS", kGcRuleWords},
        {"GC_PREFIX_SIZE", kGcPrefixSize}, {"GC_CLASS_RULE_ROWS", Renderer::kGcClassRuleSlots / 4}};
    const std::pair<const char*, unsigned> meshes[]{
        {"GC_MESH_BLADES", gm_blades}, {"GC_MESH_FLOWER", gm_flower}, {"GC_MESH_REED", gm_reed},
        {"GC_MESH_CATTAIL", gm_cattail}, {"GC_MESH_SEAGRASS", gm_seagrass},
        {"GC_MESH_BLADES_FAR", gm_blades_far}, {"GC_MESH_FLOWER_FAR", gm_flower_far}, {"GC_MESH_REED_FAR", gm_reed_far},
        {"GC_MESH_CATTAIL_FAR", gm_cattail_far}, {"GC_MESH_SEAGRASS_FAR", gm_seagrass_far},
        {"GC_MESH_DESERT", gm_thorn_bush}, {"GC_DESERT_SPECIES", unsigned(std::size(kDesertSpecies))},
        {"GC_DESERT_MAX_PLANTS", kDesertClumpMaxPlants}, {"GC_ZONE_DESERT", ambient::zone_desert}};
    std::string text = "\n";
    for (const auto& [name, value] : sizes) text += "#define " + std::string(name) + " " + std::to_string(value) + "\n";
    for (const auto& [name, value] : meshes) text += "#define " + std::string(name) + " " + std::to_string(value) + "u\n";
    // Suslanger clump species (ground_cover.h kDesertSpecies): open-ground
    // weight, oasis weight, plants per m2 inside a clump, stony-ground factor.
    text += "static const float4 kGcDesertSpecies[GC_DESERT_SPECIES]={";
    for (const auto& s : kDesertSpecies)
        text += "float4(" + std::to_string(s.open) + "," + std::to_string(s.oasis) + "," + std::to_string(s.per_m2) + "," + std::to_string(s.stony) + "),";
    text += "};\n";
    // Each species' community (ground_cover.h kDesertCommunity): companion, its
    // count range (min | max << 8), grass, its count range.
    text += "static const uint4 kGcDesertCommunity[GC_DESERT_SPECIES]={";
    for (const auto& c : kDesertCommunity)
        text += "uint4(" + std::to_string(c.companion) + "u," + std::to_string(c.cmin | c.cmax << 8) + "u," + std::to_string(c.grass) + "u," +
                std::to_string(c.gmin | c.gmax << 8) + "u),";
    text += "};\n";
    // Each species' companions and grasses (placement reads only these):
    // companion, grass, second companion, second grass.
    text += "static const uint4 kGcDesertPartners[GC_DESERT_SPECIES]={";
    for (const auto& c : kDesertCommunity)
        text += "uint4(" + std::to_string(c.companion) + "u," + std::to_string(c.grass) + "u," + std::to_string(c.companion2) + "u," +
                std::to_string(c.grass2) + "u),";
    text += "};\n";
    return text;
}
} // namespace

// One production source for asynchronous pipeline compilation and shader checks.
// rt_ray_reconstruction (D3D12 only: the host's DXIL table): the guide twin
// (GC_RR_GUIDES) of every gcPS program, in the program list's order.
void append_ground_cover_guide_programs(std::vector<ShaderProgram>& out){
    static const auto programs = [] {
        struct Built { std::vector<ShaderProgram> programs; std::vector<std::vector<D3D_SHADER_MACRO>> macros; };
        Built built; std::vector<ShaderProgram> sources; append_ground_cover_shader_programs(sources);
        for (const auto& program : sources) {
            if (std::strcmp(program.entry, "gcPS") != 0) continue;
            std::vector<D3D_SHADER_MACRO> macros;
            for (const D3D_SHADER_MACRO* define = program.defines; define && define->Name; ++define) macros.push_back(*define);
            macros.push_back({"GC_RR_GUIDES", "1"}); macros.push_back({nullptr, nullptr});
            built.macros.push_back(std::move(macros)); built.programs.push_back(program);
        }
        for (std::size_t n = 0; n < built.programs.size(); ++n) built.programs[n].defines = built.macros[n].data();
        return built;
    }();
    out.insert(out.end(), programs.programs.begin(), programs.programs.end());
}

namespace {
// The guide twin of each program of append_ground_cover_shader_programs: its
// index in append_ground_cover_guide_programs' list (the same walk), -1 for a
// program without one. The cover, snow, strand and plant card material
// programs are not one block of the list, so a twin is never pixel - gp_ps.
struct GcGuideTwins { std::vector<int> of; std::size_t count = 0; };
const GcGuideTwins& gc_guide_twins() {
    static const GcGuideTwins twins = [] {
        GcGuideTwins built; std::vector<ShaderProgram> sources; append_ground_cover_shader_programs(sources);
        built.of.assign(sources.size(), -1);
        for (std::size_t n = 0; n < sources.size(); ++n)
            if (std::strcmp(sources[n].entry, "gcPS") == 0) built.of[n] = static_cast<int>(built.count++);
        return built;
    }();
    return twins;
}
} // namespace

const std::string& owned_ground_cover_shader_source(){
    static const std::string source=
        owned_native_shader_source()+kAmbientOcclusionSurfaceShader+kSurfaceShader+kInteractionShader+ground_cover_mesh_defines()+
        kGroundCoverShader;
    return source;
}

namespace {
// Program order of append_ground_cover_shader_programs (the blob order).
enum GcProgram : unsigned {
    gp_cells, gp_scan, gp_place, gp_place_grass, gp_place_neighbour,
    gp_clump, gp_cells_desert, gp_place_desert, gp_build_desert, gp_neighbour_desert, gp_build_all_desert, gp_build_desert_still, // GC_DESERT (Suslanger maps)
    gp_habitat, gp_habitat_grass, gp_habitat_wall, gp_habitat_beach, gp_habitat_pile, gp_habitat_all,
    gp_build_grass, gp_build_grass_still, gp_build_tall, gp_build_tall_still, gp_build_debris, gp_build_wall, gp_build_beach,
    gp_build_pile, gp_build_all,  // _still: without unit tracks and snow trails
    gp_shade,                     // 2: [far maps] (soft shadows only)
    gp_prep = gp_shade + 2,       // 8: [neighbour * 4 + fog * 2 + cloud]
    gp_finalize = gp_prep + 8, gp_paint, gp_fields,
    gp_vs,                        // 4: cover, cover with point shadows, snow pile without / with trails
    gp_ps = gp_vs + 4,            // 30: [(kind * 5 + sun state) * 2 + ambient occlusion]
    gp_ps_snow = gp_ps + 30,      // 8: [(sun * 2 + point shadows) * 2 + snow trails]
    gp_ps_masked = gp_ps_snow + 8, // 10: cover [kind * 2 + ambient occlusion], snow pile [point shadows * 2 + snow trails]
    gp_ps_strand = gp_ps_masked + 10, // 12: strands [sun state * 2 + ambient occlusion], then masked [ambient occlusion]
    gp_depth_vs = gp_ps_strand + 12, // 4: cover, snow pile without / with trails, strands
    gp_depth_ps = gp_depth_vs + 4, // 3: cover, snow pile, strands
    gp_trail_vs = gp_depth_ps + 3, gp_trail_ps, gp_trail_full_vs, gp_trail_decay_ps, gp_object_vs, gp_object_ps,
    gp_snow_stamp_vs, gp_snow_stamp_ps, gp_snow_recover_ps, gp_snow_tile_vs, 
    gp_shadow_vs,                 // sun shadow casters (cover; piles never cast)
    gp_caster_list,               // the sun caster lists of a pass
    gp_cull,                      // D3D12: occlusion and the visible draw lists
    gp_owner_mark, gp_owner_list, // D3D12: owner culling of the material pass
    gp_depth_ps_owner,            // 3: the depth prepass programs with the owner target (D3D12)
    gp_plant_ps = gp_depth_ps_owner + 3, // 12: plant cards [sun state * 2 + ambient occlusion], then masked [ambient occlusion]
    gp_plant_depth_vs = gp_plant_ps + 12, gp_plant_depth_ps, // their alpha-tested prepass
    gp_plant_shadow_vs, gp_plant_shadow_ps,                  // and sun caster
    gp_plant_depth_ps_owner,      // their prepass with the owner target (D3D12)
    gp_hosted_cs,                 // hosted plants (a reported issue 3c): the hosts' records into the pool
    gp_hosted_vs,                 // 2: their material vertex program [point shadows], pulling the map's hosted models
    gp_hosted_depth_vs = gp_hosted_vs + 2, gp_hosted_shadow_vs, // their prepass and sun caster
    gp_hosted_ps,                 // 12: their pixel programs with their own art [sun state * 2 + ambient occlusion], then masked [ambient occlusion]
    gp_hosted_depth_ps = gp_hosted_ps + 12, // and their prepass
    gp_hosted_depth_ps_owner,     // and that prepass with the owner target (D3D12)
    gp_count};
// The placement shader's per-rule features (its GC_F_* guards).
enum PlaceFeature : unsigned { pf_edge = 1, pf_cluster = 2, pf_far = 4, pf_trail = 8, pf_pal1 = 16, pf_pal23 = 32,
                               pf_wall = 64, pf_beach = 128, pf_pile = 256, pf_desert = 512 };
// Placement classes, smallest first: a rule takes the first class whose
// features cover the ones it reaches. Programs per stage (cells, habitat,
// build with trails, build without); classes whose stage needs no feature of
// its own share a program.
struct PlaceClass { const char* name; unsigned features; unsigned program[4]; };
constexpr unsigned kPlaceClassCount = 6;
constexpr PlaceClass kPlaceClasses[kPlaceClassCount] = {
    {"debris", pf_pal23 | pf_desert, {gp_place, gp_habitat, gp_build_debris, gp_build_debris}}, // Suslanger maps: gp_place_desert, gp_build_desert
    {"tall tufts", pf_far | pf_trail, {gp_place, gp_habitat, gp_build_tall, gp_build_tall_still}},
    {"grass", pf_edge | pf_cluster | pf_far | pf_trail | pf_pal1, {gp_place_grass, gp_habitat_grass, gp_build_grass, gp_build_grass_still}},
    {"cave walls", pf_wall, {gp_place, gp_habitat_wall, gp_build_wall, gp_build_wall}},
    {"beach wrack", pf_beach, {gp_place, gp_habitat_beach, gp_build_beach, gp_build_beach}},
    {"piles", pf_pile, {gp_place, gp_habitat_pile, gp_build_pile, gp_build_pile}}};
// Sun states of the cover pixel programs: 0 off, then hard/soft x near/far maps.
unsigned gc_sun_state(bool on, bool soft, bool far_maps) { return on ? 1u + (soft ? 2u : 0u) + (far_maps ? 1u : 0u) : 0u; }
// Mirrors every rule-dependent guard of gcPlaceCS/gcHabitatCS/gcBuildCS.
unsigned place_features(const GroundCoverRule& r) {
    unsigned f = 0;
    const auto cluster = std::uint32_t(r.cluster), palette = std::uint32_t(r.palette);
    if (cluster != 0) f |= pf_cluster;
    if (r.mesh == gm_blades || cluster == cl_flower_patch) f |= pf_edge;
    if (r.mesh == gm_blades || r.mesh == gm_flower || r.mesh == gm_reed || r.mesh == gm_cattail || r.mesh == gm_seagrass) f |= pf_far;
    if ((r.flags & rf_tuft) || r.mesh == gm_dead_bush) f |= pf_trail;
    if (palette == pal_flower) f |= pf_pal1;
    if ((palette == pal_leaf && r.mesh != gm_needles) || palette == pal_stone) f |= pf_pal23;
    if (r.field == fd_damp || r.field == fd_wall || r.field == fd_corner || r.mesh == gm_roots) f |= pf_wall;
    if (r.field == fd_beach || (r.flags & (rf_shore_tangent | rf_shore_clumps))) f |= pf_beach;
    if ((r.flags & rf_snow_pile) || r.mesh == gm_mound) f |= pf_pile;
    // Suslanger clump rules: the debris class's GC_DESERT programs serve them
    // whole (their build compiles the tuft trails itself).
    if (r.flags & rf_desert_clump) return pf_desert;
    return f;
}
// Pixel material kinds (GC_PS_KIND): procedural colour (plain, ground, wet,
// glow), bark, stone, snow pile, painted strands, plant cards.
constexpr unsigned kPixelKindMaterials[6] = {(1u << mat_plain) | (1u << mat_ground) | (1u << mat_wet) | (1u << mat_glow),
                                             1u << mat_bark, 1u << mat_stone, 1u << mat_snow, (1u << mat_strand) | (1u << mat_wrack),
                                             1u << mat_plant};
} // namespace

// Order is the pipeline's blob order in ensure_ground_cover_pipeline (GcProgram).
void append_ground_cover_shader_programs(std::vector<ShaderProgram>& out){
    using M = D3D_SHADER_MACRO;
    static const M grass[]{{"GC_PLACE_GRASS", "1"}, {}}, debris[]{{"GC_PLACE_DEBRIS", "1"}, {}}, tall[]{{"GC_PLACE_TALL", "1"}, {}},
        neighbour[]{{"GC_PLACE_NEIGHBOUR", "1"}, {}},
        grass_still[]{{"GC_PLACE_GRASS", "1"}, {"GC_BUILD_TRAILS", "0"}, {}}, tall_still[]{{"GC_PLACE_TALL", "1"}, {"GC_BUILD_TRAILS", "0"}, {}},
        wall[]{{"GC_PLACE_WALL", "1"}, {}}, beach[]{{"GC_PLACE_BEACH", "1"}, {}}, pile[]{{"GC_PLACE_PILE", "1"}, {}};
    // Settings permutations: each list lives as long as the program table.
    static std::deque<std::vector<M>> lists;
    const auto list = [&](std::initializer_list<M> macros) {
        lists.emplace_back(macros); lists.back().push_back({}); return lists.back().data();
    };
    const char* const digit[]{"0", "1", "2", "3"};
    const auto add = [&](const char* entry, const char* profile, const M* defines) {
        out.push_back({owned_ground_cover_shader_source(), "ground_cover", defines, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3});
    };
    add("gcCellsCS", "cs_5_0", nullptr); add("gcScanCS", "cs_5_0", nullptr);
    add("gcPlaceCS", "cs_5_0", nullptr); add("gcPlaceCS", "cs_5_0", grass); add("gcNeighbourCS", "cs_5_0", neighbour);
    static const M desert[]{{"GC_DESERT", "1"}, {}}, debris_desert[]{{"GC_PLACE_DEBRIS", "1"}, {"GC_DESERT", "1"}, {}},
        neighbour_desert[]{{"GC_PLACE_NEIGHBOUR", "1"}, {"GC_DESERT", "1"}, {}};
    add("gcClumpCS", "cs_5_0", nullptr); add("gcCellsCS", "cs_5_0", desert); add("gcPlaceCS", "cs_5_0", debris_desert);
    add("gcBuildCS", "cs_5_0", debris_desert); add("gcNeighbourCS", "cs_5_0", neighbour_desert); add("gcBuildCS", "cs_5_0", neighbour_desert);
    static const M debris_desert_still[]{{"GC_PLACE_DEBRIS", "1"}, {"GC_DESERT", "1"}, {"GC_BUILD_TRAILS", "0"}, {}};
    add("gcBuildCS", "cs_5_0", debris_desert_still);
    add("gcHabitatCS", "cs_5_0", nullptr); add("gcHabitatCS", "cs_5_0", grass); add("gcHabitatCS", "cs_5_0", wall);
    add("gcHabitatCS", "cs_5_0", beach); add("gcHabitatCS", "cs_5_0", pile); add("gcHabitatCS", "cs_5_0", neighbour);
    add("gcBuildCS", "cs_5_0", grass); add("gcBuildCS", "cs_5_0", grass_still); add("gcBuildCS", "cs_5_0", tall);
    add("gcBuildCS", "cs_5_0", tall_still); add("gcBuildCS", "cs_5_0", debris); add("gcBuildCS", "cs_5_0", wall);
    add("gcBuildCS", "cs_5_0", beach); add("gcBuildCS", "cs_5_0", pile); add("gcBuildCS", "cs_5_0", neighbour);
    // Per-instance sun shadow: only with soft shadows (the pixel programs read it only then).
    for (unsigned far_maps = 0; far_maps < 2; ++far_maps)
        add("gcShadeCS", "cs_5_0", list({{"GC_SUN_SOFT", "1"}, {"GC_SUN_FAR", digit[far_maps]}}));
    for (unsigned k = 0; k < 8; ++k)
        add("gcPrepCS", "cs_5_0", list({{"GC_PREP_NEIGHBOUR", digit[k >> 2]}, {"GC_PREP_FOG", digit[(k >> 1) & 1]}, {"GC_PREP_CLOUD", digit[k & 1]}}));
    add("gcFinalizeCS", "cs_5_0", nullptr); add("gcPaintCS", "cs_5_0", nullptr);
    add("gcFieldsCS", "cs_5_0", nullptr);
    add("gcVS", "vs_5_0", list({{"GC_VS", "1"}}));
    add("gcVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_VS_POINT_SHADOWS", "1"}}));
    for (unsigned trails = 0; trails < 2; ++trails)
        add("gcVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_VS_SNOW", "1"}, {"GC_SNOW_TRAILS", digit[trails]}}));
    for (unsigned kind = 0; kind < 3; ++kind) for (unsigned sun = 0; sun < 5; ++sun) for (unsigned ao = 0; ao < 2; ++ao) {
        const unsigned soft = sun >= 3 ? 1 : 0, far_maps = sun ? (sun - 1) & 1 : 0;
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", digit[kind]}, {"GC_SUN", digit[sun ? 1 : 0]},
                                    {"GC_SUN_SOFT", digit[soft]}, {"GC_SUN_FAR", digit[far_maps]}, {"GC_AO", digit[ao]}}));
    }
    // The snow pile shades as terrain: without point shadows it takes the
    // native Low lighting, whose only difference here is no point shadow test.
    for (unsigned sun = 0; sun < 2; ++sun) for (unsigned point = 0; point < 2; ++point) for (unsigned trails = 0; trails < 2; ++trails) {
        if (point) add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "3"}, {"GC_SUN", digit[sun]}, {"GC_SNOW_TRAILS", digit[trails]}}));
        else add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "3"}, {"GC_SUN", digit[sun]}, {"GC_SNOW_TRAILS", digit[trails]},
                                        {"NATIVE_LOW", "1"}}));
    }
    // Masked material variants (depth prepass + world mask pass): cover kinds x
    // ambient occlusion, then the snow pile by point shadows x snow trails.
    for (unsigned kind = 0; kind < 3; ++kind) for (unsigned ao = 0; ao < 2; ++ao)
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", digit[kind]}, {"GC_SUN_MASK", "1"},
                                    {"GC_SUN", "0"}, {"GC_AO", digit[ao]}}));
    for (unsigned point = 0; point < 2; ++point) for (unsigned trails = 0; trails < 2; ++trails) {
        if (point) add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "3"}, {"GC_SUN_MASK", "1"}, {"GC_SUN", "0"},
                                              {"GC_SNOW_TRAILS", digit[trails]}}));
        else add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "3"}, {"GC_SUN_MASK", "1"}, {"GC_SUN", "0"},
                                        {"GC_SNOW_TRAILS", digit[trails]}, {"NATIVE_LOW", "1"}}));
    }
    // Painted strands: their own kind, so no other cover pays for their edge and paint.
    for (unsigned sun = 0; sun < 5; ++sun) for (unsigned ao = 0; ao < 2; ++ao) {
        const unsigned soft = sun >= 3 ? 1 : 0, far_maps = sun ? (sun - 1) & 1 : 0;
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "4"}, {"GC_SUN", digit[sun ? 1 : 0]},
                                    {"GC_SUN_SOFT", digit[soft]}, {"GC_SUN_FAR", digit[far_maps]}, {"GC_AO", digit[ao]}}));
    }
    for (unsigned ao = 0; ao < 2; ++ao)
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "4"}, {"GC_SUN_MASK", "1"},
                                    {"GC_SUN", "0"}, {"GC_AO", digit[ao]}}));
    // Depth prepass (alpha test only): the material programs' placement and clip.
    add("gcDepthVS", "vs_5_0", list({{"GC_VS", "1"}}));
    for (unsigned trails = 0; trails < 2; ++trails)
        add("gcDepthVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_VS_SNOW", "1"}, {"GC_SNOW_TRAILS", digit[trails]}}));
    add("gcDepthVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_PS_KIND", "4"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "0"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "3"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "4"}}));
    add("gcTrailVS", "vs_5_0", nullptr); add("gcTrailPS", "ps_5_0", nullptr); add("gcTrailFullVS", "vs_5_0", nullptr);
    add("gcTrailDecayPS", "ps_5_0", nullptr); add("gcObjectVS", "vs_5_0", nullptr); add("gcObjectPS", "ps_5_0", nullptr);
    add("gcSnowStampVS", "vs_5_0", nullptr); add("gcSnowStampPS", "ps_5_0", nullptr); add("gcSnowRecoverPS", "ps_5_0", nullptr);
    add("gcSnowTileVS", "vs_5_0", nullptr);
    // Sun shadow casters (ground_cover_shadows): cover (piles never cast).
    add("gcShadowVS", "vs_5_0", list({{"GC_VS", "1"}}));
    add("gcCasterListCS", "cs_5_0", nullptr);
    add("gcCullCS", "cs_5_0", nullptr);
    add("gcOwnerMarkCS", "cs_5_0", nullptr); add("gcOwnerListCS", "cs_5_0", nullptr);
    for (const char* kind : {"0", "3", "4"})
        add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", kind}, {"GC_DEPTH_OWNER", "1"}}));
    // Plant cards (kind 5): after every other program, so none moves.
    for (unsigned sun = 0; sun < 5; ++sun) for (unsigned ao = 0; ao < 2; ++ao) {
        const unsigned soft = sun >= 3 ? 1 : 0, far_maps = sun ? (sun - 1) & 1 : 0;
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_SUN", digit[sun ? 1 : 0]},
                                    {"GC_SUN_SOFT", digit[soft]}, {"GC_SUN_FAR", digit[far_maps]}, {"GC_AO", digit[ao]}}));
    }
    for (unsigned ao = 0; ao < 2; ++ao)
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_SUN_MASK", "1"},
                                    {"GC_SUN", "0"}, {"GC_AO", digit[ao]}}));
    add("gcDepthVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_PS_KIND", "5"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}}));
    add("gcShadowVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_SHADOW_ALPHA", "1"}}));
    add("gcShadowPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_SHADOW_ALPHA", "1"}}));
    // Their prepass with the owner target (owner culling, D3D12).
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_DEPTH_OWNER", "1"}}));
    // Hosted plants (a reported issue 3c): their append, and the plant cards' vertex
    // programs pulling their models' vertices (GC_HOSTED_VS).
    add("gcHostedCS", "cs_5_0", list({{"GC_HOSTED_CS", "1"}}));
    add("gcVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_HOSTED_VS", "1"}}));
    add("gcVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_VS_POINT_SHADOWS", "1"}, {"GC_HOSTED_VS", "1"}}));
    add("gcDepthVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_PS_KIND", "5"}, {"GC_HOSTED_VS", "1"}}));
    add("gcShadowVS", "vs_5_0", list({{"GC_VS", "1"}, {"GC_SHADOW_ALPHA", "1"}, {"GC_HOSTED_VS", "1"}}));
    // Their pixel programs: the plant cards' with the hosted models' own art (art 5).
    for (unsigned sun = 0; sun < 5; ++sun) for (unsigned ao = 0; ao < 2; ++ao) {
        const unsigned soft = sun >= 3 ? 1 : 0, far_maps = sun ? (sun - 1) & 1 : 0;
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_SUN", digit[sun ? 1 : 0]},
                                    {"GC_SUN_SOFT", digit[soft]}, {"GC_SUN_FAR", digit[far_maps]}, {"GC_AO", digit[ao]}, {"GC_HOSTED_ART", "1"}}));
    }
    for (unsigned ao = 0; ao < 2; ++ao)
        add("gcPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_SUN_MASK", "1"},
                                    {"GC_SUN", "0"}, {"GC_AO", digit[ao]}, {"GC_HOSTED_ART", "1"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_HOSTED_ART", "1"}}));
    add("gcDepthPS", "ps_5_0", list({{"GC_POINT_SHADOW_RECEIVER", "1"}, {"GC_PS_KIND", "5"}, {"GC_HOSTED_ART", "1"}, {"GC_DEPTH_OWNER", "1"}}));
}

void Renderer::release_ground_cover() noexcept {
    gc12_={};++world_programs_generation_; // its program lists (update_fire_burn_substitutes)
    gc_place_cs_.Reset(); gc_finalize_cs_.Reset(); gc_paint_cs_.Reset(); gc_fields_cs_.Reset();
    for (auto& value : gc_shade_cs_) value.Reset(); gc_caster_list_cs_.Reset();
    gc_cells_cs_.Reset(); gc_clump_cs_.Reset(); gc_cells_desert_cs_.Reset(); gc_place_desert_cs_.Reset(); gc_build_desert_cs_.Reset();
    gc_neighbour_desert_cs_.Reset(); gc_build_all_desert_cs_.Reset(); gc_build_desert_still_cs_.Reset(); gc_scan_cs_.Reset(); gc_neighbour_cs_.Reset(); gc_habitat_all_cs_.Reset(); gc_build_all_cs_.Reset();
    gc_cell_jobs_.Reset(); gc_cell_job_uav_.Reset(); gc_cell_job_srv_.Reset(); gc_cell_job_capacity_ = 0;
    gc_cell_counts_.Reset(); gc_cell_count_uav_.Reset(); gc_cell_count_srv_.Reset();
    gc_rounds_.Reset(); gc_round_uav_.Reset(); gc_round_srv_.Reset(); gc_rule_class_.Reset(); gc_rule_class_srv_.Reset();
    std::vector<GcRuleMask>().swap(gc_cell_masks_); gc_cell_masks_key_ = UINT64_MAX; gc_cell_mask_srv_.Reset(); gc_clump_ = {}; gc_cell_masks_desert_ = false;
    for (auto& stage : gc_stage_cs_) for (auto& value : stage) value.Reset();
    for (auto& value : gc_class_constants_) value.Reset();
    gc_class_rule_count_.fill(0);
    gc_candidates_.Reset(); gc_survivors_.Reset(); gc_shade_input_.Reset();
    gc_candidate_uav_.Reset(); gc_survivor_uav_.Reset(); gc_shade_input_uav_.Reset();
    for (auto& value : gc_stage_counts_) value.Reset(); for (auto& value : gc_stage_count_uav_) value.Reset();
    for (auto& value : gc_stage_count_srv_) value.Reset();
    gc_candidate_capacity_ = gc_survivor_capacity_ = 0;
    for (auto& value : gc_vs_) value.Reset();
    for (auto& value : gc_ps_) value.Reset();
    for (auto& value : gc_prep_cs_) value.Reset();
    for (auto& value : gc_depth_vs_) value.Reset(); for (auto& value : gc_depth_ps_) value.Reset();
    for (auto& value : gc_plant_ps_) value.Reset();
    gc_plant_depth_vs_.Reset(); gc_plant_depth_ps_.Reset(); gc_plant_shadow_vs_.Reset(); gc_plant_shadow_ps_.Reset();
    gc_hosted_cs_.Reset(); for (auto& value : gc_hosted_vs_) value.Reset(); gc_hosted_depth_vs_.Reset(); gc_hosted_shadow_vs_.Reset();
    for (auto& value : gc_hosted_ps_) value.Reset(); gc_hosted_depth_ps_.Reset();
    gc_draw_inputs_.Reset(); gc_draw_input_srv_.Reset(); gc_draw_input_uav_.Reset();
    std::vector<std::uint32_t>().swap(gc_tile_classes_); gc_tile_classes_key_ = UINT64_MAX;
    std::vector<std::uint8_t>().swap(gc_tree_mask_);
    for (auto& list : gc_class_rules_) list.clear();
    for (auto& value : gc_round_constants_) value.Reset();
    gc_work_.Reset(); gc_work_uav_.Reset(); gc_work_srv_.Reset();
    gc_frame_constants_.Reset(); for (auto& pass : gc_draw_constants_) for (auto& value : pass) value.Reset(); gc_paint_constants_.Reset();
    gc_trail_vs_.Reset(); gc_trail_ps_.Reset(); gc_trail_full_vs_.Reset(); gc_trail_decay_ps_.Reset();
    gc_object_vs_.Reset();gc_object_ps_.Reset();gc_object_mask_.Reset();gc_object_rtv_.Reset();gc_object_srv_.Reset();
    gc_objects_.Reset();gc_object_input_srv_.Reset();std::vector<FootprintSplat>().swap(gc_object_input_);
    std::vector<FootprintSplat>().swap(gc_object_drawn_);gc_object_mask_current_=false;
    gc_object_capacity_=gc_object_width_=gc_object_height_=0;
    for (unsigned k = 0; k < 2; ++k) { gc_trail_[k].Reset(); gc_trail_rtv_[k].Reset(); gc_trail_srv_[k].Reset(); }
    gc_trail_sources_.Reset();gc_trail_sources_rtv_.Reset();gc_trail_sources_srv_.Reset();
    gc_trail_index_ = 0; gc_trail_recovery_ = 0; gc_trail_seconds_ = -1;
    gc_footprints_.Reset(); gc_footprint_srv_.Reset(); gc_trail_blend_.Reset(); gc_trail_depth_.Reset();
    std::vector<FootprintSplat>().swap(gc_footprint_input_);
    gc_footprint_capacity_ = gc_trail_width_ = gc_trail_height_ = 0;
    gc_snow_stamp_vs_.Reset(); gc_snow_stamp_ps_.Reset(); gc_snow_recover_ps_.Reset(); gc_snow_tile_vs_.Reset();
    gc_snow_tiles_ = {}; gc_snow_active_ = {}; gc_snow_full_writes_ = 0;
    for (unsigned k = 0; k < 2; ++k) { gc_snow_[k].Reset(); gc_snow_rtv_[k].Reset(); gc_snow_srv_[k].Reset(); }
    gc_snow_segments_.Reset(); gc_snow_segment_srv_.Reset(); gc_snow_segment_capacity_ = 0; gc_snow_index_ = 0;
    gc_snow_valid_ = false; gc_snow_seconds_ = -1; gc_snow_tracks_.clear(); snow_terrain_srv_.Reset(); snow_terrain12_.reset();
    gc_vertices_.Reset(); gc_vertex_srv_.Reset(); gc_indices_.Reset(); gc_rules_.Reset(); gc_rule_srv_.Reset(); gc_cave_art_srv_.Reset();
    gc_args_.Reset(); gc_args_uav_.Reset(); gc_counts_.Reset(); gc_counts_uav_.Reset(); gc_count_passes_ = 0;
    gc_caster_slots_.Reset(); for (auto& view : gc_caster_slot_srv_) view.Reset(); gc_caster_slot_uav_.Reset();
    gc_caster_args_.Reset(); gc_caster_args_uav_.Reset(); gc_caster_args_passes_ = 0;
    gc_overflow_.Reset(); gc_overflow_uav_.Reset(); gc_overflow_passes_ = 0;
    for (auto& value : gc_count_readback_) value.Reset();
    gc_instances_.Reset(); gc_instance_srv_.Reset(); gc_instance_uav_.Reset();
    gc_fields_srv_.Reset(); gc_color_.Reset(); gc_color_srv_.Reset(); gc_color_uav_.Reset();
    release_ground_cover_terrain2(); gc_t2_cs_.Reset(); gc_t2_constants_.Reset(); gc_t2_failed_ = false;
    gc_tiles_srv_.Reset(); gc_bark_srv_.Reset(); gc_stone_srv_.Reset(); gc_trees_srv_.Reset();
    for (auto& view : gc_plant_srv_) view.Reset();
    gc_zone_pieces_.Reset(); gc_zone_srv_.Reset(); gc_zone_uploaded_.clear();
    gc_raster_.Reset(); gc_depth_.Reset(); gc_blend_.Reset(); gc_clamp_.Reset(); gc_wrap_.Reset();
    gc_shadow_vs_.Reset();
    gc_main_casters_ = {}; gc_neighbour_casters_.clear(); gc_shadow_ready_ = false;
    gc_map_.reset(); gc_material_state_.clear(); gc_neighbours_.clear();
    for (auto& pass : gc_capacity_) pass.fill(0); gc_pass_count_ = 0; gc_instance_capacity_ = 0; gc_readback_head_ = gc_readback_pending_ = 0;
    gc_map_generation_ = 0; gc_failed_ = false; gc_grow_ = false;
    gc_hosted_.Reset(); gc_hosted_srv_.Reset(); gc_hosted_vertices_.Reset(); gc_hosted_vertex_srv_.Reset();
    gc_hosted_indices_.Reset(); gc_hosted_index_srv_.Reset(); gc_hosted_art_srv_.Reset();
    gc_hosted_frame_ = {}; gc_hosted_uploaded_ = UINT64_MAX; gc_hosted_count_ = 0; release_hosted_tiers();
    if (gc_compile_.valid()) gc_compile_ = {}; // waits for a running compile
}

// World change (release_world_state): every map-scoped field, map and
// demand-grown pool goes; shaders, states and the fixed rule/mesh buffers of
// ensure_ground_cover_pipeline stay. Each released resource is recreated by
// its own null/capacity check at the new map's demand (gc_map_generation_ 0
// rebuilds the map fields; an empty pool starts from the rule estimate).
void Renderer::release_ground_cover_world() noexcept {
    // Keep immutable meshes/rules and programs; release map and demand-sized
    // resources through the executor's existing fence owner.
    auto programs=std::move(gc12_.programs);
    auto vertices=std::move(gc12_.vertices),indices=std::move(gc12_.indices),rules=std::move(gc12_.rules),rule_class=std::move(gc12_.rule_class);
    auto cave_art=std::move(gc12_.cave_art); // with the immutable meshes
    const auto classes=gc12_.classes;
    const auto cull_mesh=gc12_.cull_mesh; // bounds share the immutable meshes' lifetime
    gc12_={};++world_programs_generation_; // its guide list goes (update_fire_burn_substitutes)
    gc12_.programs=std::move(programs);gc12_.vertices=std::move(vertices);gc12_.indices=std::move(indices);
    gc12_.rules=std::move(rules);gc12_.rule_class=std::move(rule_class);gc12_.classes=classes;gc12_.cave_art=std::move(cave_art);
    gc12_.cull_mesh=cull_mesh;
    gc_shadow_ready_ = false; // the pool holds the previous world's cover
    bridge_release_ground_contacts();
    gc_hosted_.Reset(); gc_hosted_srv_.Reset(); gc_hosted_vertices_.Reset(); gc_hosted_vertex_srv_.Reset();
    gc_hosted_indices_.Reset(); gc_hosted_index_srv_.Reset(); gc_hosted_art_srv_.Reset();
    gc_hosted_frame_ = {}; gc_hosted_uploaded_ = UINT64_MAX; gc_hosted_count_ = 0; release_hosted_tiers();
    gc_cell_jobs_.Reset(); gc_cell_job_uav_.Reset(); gc_cell_job_srv_.Reset(); gc_cell_job_capacity_ = 0;
    std::vector<GcRuleMask>().swap(gc_cell_masks_); gc_cell_masks_key_ = UINT64_MAX; gc_cell_mask_srv_.Reset(); gc_clump_ = {}; gc_cell_masks_desert_ = false;
    gc_candidates_.Reset(); gc_survivors_.Reset(); gc_candidate_uav_.Reset(); gc_survivor_uav_.Reset();
    gc_candidate_capacity_ = gc_survivor_capacity_ = 0;
    gc_instances_.Reset(); gc_instance_srv_.Reset(); gc_instance_uav_.Reset();
    gc_shade_input_.Reset(); gc_shade_input_uav_.Reset();
    gc_draw_inputs_.Reset(); gc_draw_input_srv_.Reset(); gc_draw_input_uav_.Reset();
    gc_caster_slots_.Reset(); for (auto& view : gc_caster_slot_srv_) view.Reset(); gc_caster_slot_uav_.Reset();
    gc_caster_args_.Reset(); gc_caster_args_uav_.Reset(); gc_caster_args_passes_ = 0;
    for (auto& pass : gc_draw_constants_) for (auto& value : pass) value.Reset();
    gc_main_casters_ = {}; gc_neighbour_casters_.clear();
    // Counts still in flight describe the previous map's pools.
    for (auto& pass : gc_capacity_) pass.fill(0); gc_pass_count_ = 0; gc_instance_capacity_ = 0; gc_grow_ = false; gc_readback_pending_ = 0;
    std::vector<std::uint32_t>().swap(gc_tile_classes_); gc_tile_classes_key_ = UINT64_MAX;
    std::vector<std::uint8_t>().swap(gc_tree_mask_);
    gc_object_mask_.Reset(); gc_object_rtv_.Reset(); gc_object_srv_.Reset();
    gc_objects_.Reset(); gc_object_input_srv_.Reset();
    std::vector<FootprintSplat>().swap(gc_object_input_); std::vector<FootprintSplat>().swap(gc_object_drawn_);
    gc_object_mask_current_ = false; gc_object_capacity_ = gc_object_width_ = gc_object_height_ = 0;
    for (unsigned k = 0; k < 2; ++k) { gc_trail_[k].Reset(); gc_trail_rtv_[k].Reset(); gc_trail_srv_[k].Reset(); }
    gc_trail_sources_.Reset(); gc_trail_sources_rtv_.Reset(); gc_trail_sources_srv_.Reset();
    gc_trail_index_ = 0; gc_trail_recovery_ = 0; gc_trail_seconds_ = -1;
    gc_footprints_.Reset(); gc_footprint_srv_.Reset();
    std::vector<FootprintSplat>().swap(gc_footprint_input_);
    gc_footprint_capacity_ = gc_trail_width_ = gc_trail_height_ = 0;
    gc_snow_tiles_ = {}; gc_snow_active_ = {}; gc_snow_full_writes_ = 0;
    for (unsigned k = 0; k < 2; ++k) { gc_snow_[k].Reset(); gc_snow_rtv_[k].Reset(); gc_snow_srv_[k].Reset(); }
    gc_snow_segments_.Reset(); gc_snow_segment_srv_.Reset(); gc_snow_segment_capacity_ = 0; gc_snow_index_ = 0;
    gc_snow_valid_ = false; gc_snow_seconds_ = -1; gc_snow_map_generation_ = 0; snow_terrain_srv_.Reset(); snow_terrain12_.reset();
    decltype(gc_snow_tracks_)().swap(gc_snow_tracks_);
    decltype(gc_snow_prints_)().swap(gc_snow_prints_);
    decltype(gc_snow_segment_input_)().swap(gc_snow_segment_input_);
    decltype(gc_unit_input_)().swap(gc_unit_input_);
    decltype(gc_unit_trails_)().swap(gc_unit_trails_);
    gc_overflow_.Reset(); gc_overflow_uav_.Reset(); gc_overflow_passes_ = 0;
    gc_fields_srv_.Reset(); gc_color_.Reset(); gc_color_srv_.Reset(); gc_color_uav_.Reset(); gc_tiles_srv_.Reset();
    release_ground_cover_terrain2(); gc_t2_failed_ = false;
    gc_bark_srv_.Reset(); gc_stone_srv_.Reset(); gc_trees_srv_.Reset();
    for (auto& view : gc_plant_srv_) view.Reset();
    gc_zone_pieces_.Reset(); gc_zone_srv_.Reset(); gc_zone_uploaded_.clear();
    gc_map_.reset(); std::vector<std::uint8_t>().swap(gc_material_state_);
    gc_map_generation_ = 0;
    // Emptied by release_neighbour_maps; give back the vector itself.
    if (gc_neighbours_.empty()) decltype(gc_neighbours_)().swap(gc_neighbours_);
}

// A reload of the same map (release_world_state) keeps the map's fields,
// pools and paint; everything units, spells or live objects wrote starts over.
void Renderer::reset_ground_cover_save_state() noexcept {
    bridge_release_ground_contacts();
    // The next sun pass draws the last recorded casters: those of the old play.
    gc_shadow_ready_ = false;
    for (auto& pass : gc12_.casters) { pass.frame.clear(); pass.ground.reset(); }
    gc_hosted_frame_ = {}; gc_hosted_uploaded_ = UINT64_MAX; gc_hosted_count_ = 0; release_hosted_tiers();
    gc12_.hosted.reset(); gc12_.hosted_vertices.reset(); gc12_.hosted_indices.reset(); gc12_.hosted_art.reset();
    gc_object_mask_current_ = false; gc_object_input_.clear(); gc_object_drawn_.clear();
    gc_footprint_input_.clear(); gc_trail_recovery_ = 0; gc_trail_seconds_ = -1; // the next field clears first
    snow_terrain12_.reset();
    gc_snow_valid_ = false; gc_snow_seconds_ = -1; gc_snow_index_ = 0; gc_snow_tiles_ = {}; gc_snow_active_ = {}; gc_snow_full_writes_ = 0;
    gc_snow_tracks_.clear(); gc_snow_prints_.clear(); gc_snow_history_.clear(); gc_snow_segment_input_.clear();
    gc_unit_input_.clear(); gc_unit_trails_.clear();
}

// Shaders load on a worker as soon as the option is on, so no frame waits;
// cover stays absent until they are ready. The build embeds their bytecode
// (shader_cache.h); FXC (about 37 s over the shared world source) runs only
// for a program missing from that table. S_FALSE: not ready yet.
HRESULT Renderer::ensure_ground_cover_pipeline() noexcept {
    if (gc_place_cs_) return S_OK;
    if (!gc_compile_.valid()) {
        try {
            std::vector<ShaderProgram> programs;
            append_ground_cover_shader_programs(programs);
            gc_compile_total_ = programs.size();
            gc_compile_done_ = std::make_shared<std::atomic<std::size_t>>(0);
            gc_compile_ = std::async(std::launch::async, [programs = std::move(programs), done = gc_compile_done_]() {
                const BackgroundWorkerPriority priority;
                std::vector<ComPtr<ID3DBlob>> blobs(programs.size());
                for (std::size_t k = 0; k < programs.size(); ++k) {
                    ComPtr<ID3DBlob> errors;
                    if (FAILED(compile_shader(programs[k], &blobs[k], &errors))) {
                        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
                        blobs.clear();
                        break;
                    }
                    ++*done;
                }
                return blobs;
            });
        } catch (...) { return E_OUTOFMEMORY; }
        return S_FALSE;
    }
    if (gc_compile_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return S_FALSE;
    std::vector<ComPtr<ID3DBlob>> blobs;
    try { blobs = gc_compile_.get(); } catch (...) { return E_FAIL; }
    if (blobs.size() != gp_count) return E_FAIL;
    for (const auto& blob : blobs) if (!blob) return E_FAIL;
    static_assert(kPlaceClassCount == kGcPlaceClasses, "placement class table");
    HRESULT hr = S_OK;
    const auto blob_cs = [&](unsigned program, ComPtr<ID3D11ComputeShader>& shader) {
        return create_shader(device_.Get(),blobs[program]->GetBufferPointer(), blobs[program]->GetBufferSize(), nullptr, &shader);
    };
    const auto blob_vs = [&](unsigned program, ComPtr<ID3D11VertexShader>& shader) {
        return create_shader(device_.Get(),blobs[program]->GetBufferPointer(), blobs[program]->GetBufferSize(), nullptr, &shader);
    };
    const auto blob_ps = [&](unsigned program, ComPtr<ID3D11PixelShader>& shader) {
        return create_shader(device_.Get(),blobs[program]->GetBufferPointer(), blobs[program]->GetBufferSize(), nullptr, &shader);
    };
    if (FAILED(hr = blob_cs(gp_finalize, gc_finalize_cs_)) || FAILED(hr = blob_cs(gp_paint, gc_paint_cs_)) ||
        FAILED(hr = blob_cs(gp_shade, gc_shade_cs_[0])) || FAILED(hr = blob_cs(gp_shade + 1, gc_shade_cs_[1])) ||
        FAILED(hr = blob_vs(gp_object_vs, gc_object_vs_)) || FAILED(hr = blob_ps(gp_object_ps, gc_object_ps_)) ||
        FAILED(hr = blob_cs(gp_fields, gc_fields_cs_)) ||
        FAILED(hr = blob_vs(gp_trail_vs, gc_trail_vs_)) || FAILED(hr = blob_ps(gp_trail_ps, gc_trail_ps_)) ||
        FAILED(hr = blob_vs(gp_trail_full_vs, gc_trail_full_vs_)) || FAILED(hr = blob_ps(gp_trail_decay_ps, gc_trail_decay_ps_)) ||
        FAILED(hr = blob_vs(gp_snow_stamp_vs, gc_snow_stamp_vs_)) || FAILED(hr = blob_ps(gp_snow_stamp_ps, gc_snow_stamp_ps_)) ||
        FAILED(hr = blob_ps(gp_snow_recover_ps, gc_snow_recover_ps_)) || FAILED(hr = blob_vs(gp_snow_tile_vs, gc_snow_tile_vs_))) return hr;
    for (unsigned k = 0; k < gc_vs_.size(); ++k)
        if (FAILED(hr = blob_vs(gp_vs + k, gc_vs_[k]))) return hr;
    for (unsigned k = 0; k < gc_ps_.size(); ++k)
        if (FAILED(hr = blob_ps(gp_ps + k, gc_ps_[k]))) return hr;
    for (unsigned k = 0; k < gc_prep_cs_.size(); ++k)
        if (FAILED(hr = blob_cs(gp_prep + k, gc_prep_cs_[k]))) return hr;
    if (FAILED(hr = blob_cs(gp_cells, gc_cells_cs_)) || FAILED(hr = blob_cs(gp_clump, gc_clump_cs_)) || FAILED(hr = blob_cs(gp_scan, gc_scan_cs_)) ||
        FAILED(hr = blob_cs(gp_cells_desert, gc_cells_desert_cs_)) || FAILED(hr = blob_cs(gp_place_desert, gc_place_desert_cs_)) ||
        FAILED(hr = blob_cs(gp_build_desert, gc_build_desert_cs_)) || FAILED(hr = blob_cs(gp_neighbour_desert, gc_neighbour_desert_cs_)) ||
        FAILED(hr = blob_cs(gp_build_all_desert, gc_build_all_desert_cs_)) || FAILED(hr = blob_cs(gp_build_desert_still, gc_build_desert_still_cs_)) ||
        FAILED(hr = blob_cs(gp_place_neighbour, gc_neighbour_cs_)) || FAILED(hr = blob_cs(gp_habitat_all, gc_habitat_all_cs_)) ||
        FAILED(hr = blob_cs(gp_build_all, gc_build_all_cs_))) return hr;
    for (unsigned k = 0; k < gc_depth_vs_.size(); ++k)
        if (FAILED(hr = blob_vs(gp_depth_vs + k, gc_depth_vs_[k]))) return hr;
    for (unsigned k = 0; k < gc_depth_ps_.size(); ++k)
        if (FAILED(hr = blob_ps(gp_depth_ps + k, gc_depth_ps_[k]))) return hr;
    if (FAILED(hr = blob_vs(gp_shadow_vs, gc_shadow_vs_))) return hr;
    for (unsigned k = 0; k < gc_plant_ps_.size(); ++k)
        if (FAILED(hr = blob_ps(gp_plant_ps + k, gc_plant_ps_[k]))) return hr;
    if (FAILED(hr = blob_vs(gp_plant_depth_vs, gc_plant_depth_vs_)) || FAILED(hr = blob_ps(gp_plant_depth_ps, gc_plant_depth_ps_)) ||
        FAILED(hr = blob_vs(gp_plant_shadow_vs, gc_plant_shadow_vs_)) || FAILED(hr = blob_ps(gp_plant_shadow_ps, gc_plant_shadow_ps_))) return hr;
    if (FAILED(hr = blob_cs(gp_caster_list, gc_caster_list_cs_))) return hr;
    if (FAILED(hr = blob_cs(gp_hosted_cs, gc_hosted_cs_)) || FAILED(hr = blob_vs(gp_hosted_vs, gc_hosted_vs_[0])) ||
        FAILED(hr = blob_vs(gp_hosted_vs + 1, gc_hosted_vs_[1])) || FAILED(hr = blob_vs(gp_hosted_depth_vs, gc_hosted_depth_vs_)) ||
        FAILED(hr = blob_vs(gp_hosted_shadow_vs, gc_hosted_shadow_vs_)) || FAILED(hr = blob_ps(gp_hosted_depth_ps, gc_hosted_depth_ps_))) return hr;
    for (unsigned k = 0; k < gc_hosted_ps_.size(); ++k)
        if (FAILED(hr = blob_ps(gp_hosted_ps + k, gc_hosted_ps_[k]))) return hr;
    for (UINT round = 0; round < kGcMaxRounds; ++round) { // GcRun: the round index, bound per round
        const UINT values[4]{round, 0, 0, 0};
        if (FAILED(hr = make_buffer(device_.Get(), 16, D3D11_BIND_CONSTANT_BUFFER, 0, 0, values, gc_round_constants_[round],
                D3D11_USAGE_IMMUTABLE))) return hr;
    }
    // Cell job counts (6 words) and per class and round the dispatch arguments
    // and first job; each rule's placement class.
    {
        const auto raw = [&](UINT bytes, UINT misc, ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11UnorderedAccessView>& uav,
                             ComPtr<ID3D11ShaderResourceView>& srv) {
            D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
            v.BufferEx.NumElements = bytes / 4; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
            HRESULT result = make_buffer(device_.Get(), bytes, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                misc | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, nullptr, buffer);
            if (SUCCEEDED(result)) result = make_raw_uav(device_.Get(), buffer.Get(), bytes, uav);
            if (SUCCEEDED(result)) result = device_->CreateShaderResourceView(buffer.Get(), &v, &srv);
            return result;
        };
        if (FAILED(hr = raw(kPlaceClassCount * 4 + 8, 0, gc_cell_counts_, gc_cell_count_uav_, gc_cell_count_srv_)) ||
            FAILED(hr = raw(kPlaceClassCount * kGcMaxRounds * 16, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, gc_rounds_, gc_round_uav_, gc_round_srv_)))
            return hr;
    }
    // Placement classes: every rule in the first class covering its features;
    // each class walks its rules in table order (the rule index hashes them).
    {
        const auto& rules = rule_table();
        for (auto& list : gc_class_rules_) list.clear();
        struct { std::uint32_t count, slot, padding[2], rules[kGcClassRuleSlots]; } classes[kPlaceClassCount]{};
        static_assert(sizeof(classes[0]) == 16 + kGcClassRuleSlots * 4 && kGcClassRuleSlots >= kGroundCoverRuleCount, "GcPlace constants");
        for (std::uint32_t index = 0; index < rules.size(); ++index) {
            const unsigned needs = place_features(rules[index]);
            unsigned c = 0;
            while (c < kPlaceClassCount && (needs & ~kPlaceClasses[c].features)) ++c;
            if (c == kPlaceClassCount) { // a rule no placement program serves
                char text[160];
                std::snprintf(text, sizeof(text), "EID3D11 ground cover: rule %u (mesh %u) fits no placement kernel; ground cover omitted.\n",
                              index, rules[index].mesh);
                OutputDebugStringA(text);
                return E_FAIL;
            }
            classes[c].rules[classes[c].count++] = index;
            gc_class_rules_[c].push_back(index);
        }
        for (unsigned c = 0; c < kPlaceClassCount; ++c) {
            classes[c].slot = c; gc_class_rule_count_[c] = classes[c].count;
            if (FAILED(hr = make_buffer(device_.Get(), sizeof(classes[c]), D3D11_BIND_CONSTANT_BUFFER, 0, 0, &classes[c],
                    gc_class_constants_[c], D3D11_USAGE_IMMUTABLE))) return hr;
            for (unsigned stage = 0; stage < 4; ++stage)
                if (FAILED(hr = blob_cs(kPlaceClasses[c].program[stage], gc_stage_cs_[stage][c]))) return hr;
        }
        // Each rule's class for the cell pass, from the assignment just made.
        std::vector<std::uint32_t> rule_class(rules.size(), 0);
        for (unsigned c = 0; c < kPlaceClassCount; ++c) for (const std::uint32_t r : gc_class_rules_[c]) rule_class[r] = c;
        if (FAILED(hr = make_buffer(device_.Get(), UINT(rule_class.size() * 4), D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4,
                rule_class.data(), gc_rule_class_, D3D11_USAGE_IMMUTABLE)) ||
            FAILED(hr = make_structured_srv(device_.Get(), gc_rule_class_.Get(), UINT(rule_class.size()), gc_rule_class_srv_))) return hr;
        // Pixel and vertex permutation per mesh from its rules' materials (far
        // meshes take their near mesh's rules); one kind must cover them all.
        std::array<unsigned, gm_count> materials{};
        for (const auto& rule : rules) {
            const unsigned bit = 1u << (std::uint32_t(rule.material) & 15u);
            materials[rule.mesh] |= bit;
            const std::uint32_t far_mesh = rule.mesh == gm_blades ? gm_blades_far : rule.mesh == gm_flower ? gm_flower_far :
                rule.mesh == gm_reed ? gm_reed_far : rule.mesh == gm_cattail ? gm_cattail_far : rule.mesh == gm_seagrass ? gm_seagrass_far : rule.mesh;
            materials[far_mesh] |= bit;
        }
        for (unsigned m = 0; m < gm_count; ++m) {
            unsigned kind = 0;
            while (kind < kGcPixelKinds && (materials[m] & ~kPixelKindMaterials[kind])) ++kind;
            if (kind == kGcPixelKinds) {
                OutputDebugStringA("EID3D11 ground cover: a cover mesh mixes pixel material kinds; ground cover omitted.\n");
                return E_FAIL;
            }
            gc_mesh_kind_[m] = std::uint8_t(hosted_mesh(m) ? 5u : kind); // hosted plants: plant cards, no rules
        }
        // Large cover for its sun shadow level 1 (ground_cover_shadows): the meshes
        // the rule table gives the widest LOD range (lod_near >= 70 m: fallen logs
        // and branches, dead bushes, snow and sand piles, 0.4-1.4 m), the ones it
        // keeps whole at every distance because their size reads from afar
        // (gc_shadow_caster_mask leaves the piles out).
        gc_large_mesh_mask_ = 0;
        for (const auto& rule : rules) if (rule.lod_near >= 70) gc_large_mesh_mask_ |= std::uint64_t(1) << rule.mesh;
        // Cave wall roots (0.4-0.9 m, lod_near 60) are large too (user decision
        // 2026-10-25), by their mesh class rather than a lower threshold.
        gc_large_mesh_mask_ |= std::uint64_t(1) << gm_roots;
        // Hosted plants cover their host's walls: large casters too.
        for (unsigned m = gm_first_hosted; m < gm_count; ++m) gc_large_mesh_mask_ |= std::uint64_t(1) << m;
    }
    // Placed-instance work of each pass (gcFinalizeCS): dispatch arguments,
    // total and per-mesh prefix, read by the per-instance passes.
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        v.BufferEx.NumElements = 4 + gm_count; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(hr = make_buffer(device_.Get(), (4 + gm_count) * 4, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, nullptr, gc_work_)) ||
            FAILED(hr = make_raw_uav(device_.Get(), gc_work_.Get(), (4 + gm_count) * 4, gc_work_uav_)) ||
            FAILED(hr = device_->CreateShaderResourceView(gc_work_.Get(), &v, &gc_work_srv_))) return hr;
    }
    // Stage counts and dispatch arguments, one buffer per producing stage:
    // per class and round (groups, 1, 1, count), reset once per placement pass.
    for (unsigned k = 0; k < 2; ++k) {
        const UINT bytes = kPlaceClassCount * kGcMaxRounds * 16;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_R32_TYPELESS; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        v.BufferEx.NumElements = bytes / 4; v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(hr = make_buffer(device_.Get(), bytes, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, nullptr, gc_stage_counts_[k])) ||
            FAILED(hr = make_raw_uav(device_.Get(), gc_stage_counts_[k].Get(), bytes, gc_stage_count_uav_[k])) ||
            FAILED(hr = device_->CreateShaderResourceView(gc_stage_counts_[k].Get(), &v, &gc_stage_count_srv_[k]))) return hr;
    }
    if (FAILED(hr = gc_create_mesh_buffers())) return hr;
    const auto& rules = rule_table();
    if (FAILED(hr = make_buffer(device_.Get(), UINT(sizeof(rules)), D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            sizeof(GroundCoverRule), rules.data(), gc_rules_, D3D11_USAGE_IMMUTABLE)) ||
        FAILED(hr = make_structured_srv(device_.Get(), gc_rules_.Get(), UINT(rules.size()), gc_rule_srv_))) return hr;
    // The per-pass counts and their readbacks are sized by the passes a frame
    // places (render_ground_cover).
    if (FAILED(hr = make_buffer(device_.Get(), sizeof(GroundCoverConstants), D3D11_BIND_CONSTANT_BUFFER, 0, 0, nullptr,
            gc_frame_constants_, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE)) ||
        FAILED(hr = make_buffer(device_.Get(), 16, D3D11_BIND_CONSTANT_BUFFER, 0, 0, nullptr, gc_paint_constants_,
            D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE))) return hr;
    D3D11_RASTERIZER_DESC raster{}; raster.FillMode = D3D11_FILL_SOLID; raster.CullMode = D3D11_CULL_NONE; raster.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC depth{}; depth.DepthEnable = TRUE; depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    D3D11_BLEND_DESC blend{}; for (auto& target : blend.RenderTarget) target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_BLEND_DESC trail_blend{};
    auto& trail_target = trail_blend.RenderTarget[0];
    trail_target.BlendEnable = TRUE; trail_target.SrcBlend = trail_target.DestBlend = D3D11_BLEND_ONE;
    trail_target.BlendOp = trail_target.BlendOpAlpha = D3D11_BLEND_OP_MAX;
    trail_target.SrcBlendAlpha = trail_target.DestBlendAlpha = D3D11_BLEND_ONE;
    trail_target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED|D3D11_COLOR_WRITE_ENABLE_GREEN;
    D3D11_DEPTH_STENCIL_DESC trail_depth{}; trail_depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    D3D11_SAMPLER_DESC clamp{}; clamp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    clamp.AddressU = clamp.AddressV = clamp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; clamp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(hr = device_->CreateRasterizerState(&raster, &gc_raster_)) || FAILED(hr = device_->CreateDepthStencilState(&depth, &gc_depth_)) ||
        FAILED(hr = device_->CreateDepthStencilState(&trail_depth, &gc_trail_depth_)) ||
        FAILED(hr = device_->CreateBlendState(&trail_blend, &gc_trail_blend_)) ||
        FAILED(hr = device_->CreateBlendState(&blend, &gc_blend_)) || FAILED(hr = device_->CreateSamplerState(&clamp, &gc_clamp_))) return hr;
    // Last: the placement shader marks the pipeline complete.
    return blob_cs(gp_place, gc_place_cs_);
}

// Immutable meshes: one vertex buffer read by vertex ID, absolute indices,
// and the indirect arguments (5 per mesh; instance counts written by the
// placement atomics) with every count zero.
HRESULT Renderer::gc_create_mesh_buffers() noexcept {
    HRESULT hr = S_OK;
    try {
        const auto meshes = build_meshes();
        std::vector<GcVertex> vertices; std::vector<std::uint32_t> indices;
        for (unsigned m = 0; m < gm_count; ++m) {
            const auto base = static_cast<std::uint32_t>(vertices.size());
            gc_mesh_first_vertex_[m] = base;
            gc_mesh_first_index_[m] = static_cast<UINT>(indices.size());
            gc_mesh_index_count_[m] = static_cast<UINT>(meshes[m].i.size());
            vertices.insert(vertices.end(), meshes[m].v.begin(), meshes[m].v.end());
            for (const auto index : meshes[m].i) indices.push_back(base + index);
        }
        gc_vertices_.Reset(); gc_vertex_srv_.Reset(); gc_indices_.Reset();
        if (FAILED(hr = make_buffer(device_.Get(), UINT(vertices.size() * sizeof(GcVertex)), D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GcVertex), vertices.data(), gc_vertices_, D3D11_USAGE_IMMUTABLE)) ||
            FAILED(hr = make_structured_srv(device_.Get(), gc_vertices_.Get(), UINT(vertices.size()), gc_vertex_srv_)) ||
            FAILED(hr = make_buffer(device_.Get(), UINT(indices.size() * 4), D3D11_BIND_INDEX_BUFFER, 0, 0, indices.data(),
                gc_indices_, D3D11_USAGE_IMMUTABLE))) return hr;
    } catch (...) { return E_OUTOFMEMORY; }
    for (unsigned m = 0; m < gm_count; ++m)
        gc_args_template_[m] = {gc_mesh_index_count_[m], 0u, gc_mesh_first_index_[m], 0u, 0u};
    // The cave lichen colonies' art: with the meshes (none: they draw opaque cards, no colonies).
    gc_cave_art_srv_.Reset();
    {
        UINT w = 0, h = 0; std::vector<std::vector<std::uint8_t>> levels;
        if (cave_lichen_art(w, h, levels)) {
            std::vector<D3D11_SUBRESOURCE_DATA> initial;
            for (const auto& level : levels) initial.push_back({level.data(), std::max(1u, (w >> UINT(initial.size())) / 4) * 8, 0});
            D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = UINT(levels.size()); d.ArraySize = 1; d.Format = DXGI_FORMAT_BC1_UNORM;
            d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> art;
            if (SUCCEEDED(device_->CreateTexture2D(&d, initial.data(), &art))) device_->CreateShaderResourceView(art.Get(), nullptr, &gc_cave_art_srv_);
        }
    }
    gc_caster_args_.Reset(); gc_caster_args_uav_.Reset(); gc_caster_args_passes_ = 0; // rebuilt from this template
    gc_args_.Reset(); gc_args_uav_.Reset();
    if (FAILED(hr = make_buffer(device_.Get(), UINT(sizeof(gc_args_template_)), D3D11_BIND_UNORDERED_ACCESS,
            D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, gc_args_template_.data(), gc_args_)) ||
        FAILED(hr = make_raw_uav(device_.Get(), gc_args_.Get(), UINT(sizeof(gc_args_template_)), gc_args_uav_))) return hr;
    return S_OK;
}

// Fields per metre (gcFieldsCS) from one terrain's area classes, heights,
// base types and sea mask, and its empty colour map (texels per 2 m tile,
// with mips, alpha 0 until painted). Shared by the active and neighbour maps.
HRESULT Renderer::build_ground_cover_surfaces(ID3D11ShaderResourceView* area, ID3D11ShaderResourceView* height,
    ID3D11ShaderResourceView* ground, ID3D11ShaderResourceView* type, ID3D11ShaderResourceView* sea, UINT tiles_x, UINT tiles_y,
    UINT color_texels, ComPtr<ID3D11ShaderResourceView>& fields_srv, ComPtr<ID3D11Texture2D>& color,
    ComPtr<ID3D11ShaderResourceView>& color_srv, ComPtr<ID3D11UnorderedAccessView>& color_uav) noexcept {
    HRESULT hr = S_OK;
    const UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> fields;
    ComPtr<ID3D11UnorderedAccessView> fields_uav;
    if (FAILED(hr = make_texture(device_.Get(), tiles_x * 2, tiles_y * 2, DXGI_FORMAT_R8G8B8A8_UNORM, 1, bind, 0, fields)) ||
        FAILED(hr = device_->CreateUnorderedAccessView(fields.Get(), nullptr, &fields_uav)) ||
        FAILED(hr = device_->CreateShaderResourceView(fields.Get(), nullptr, &fields_srv))) return hr;
    if (FAILED(hr = make_texture(device_.Get(), tiles_x * color_texels, tiles_y * color_texels, DXGI_FORMAT_R8G8B8A8_UNORM, 0,
            bind | D3D11_BIND_RENDER_TARGET, D3D11_RESOURCE_MISC_GENERATE_MIPS, color))) return hr;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(hr = device_->CreateUnorderedAccessView(color.Get(), &uav, &color_uav)) ||
        FAILED(hr = device_->CreateShaderResourceView(color.Get(), nullptr, &color_srv))) return hr;
    const float zero[4]{};
    context_->ClearUnorderedAccessViewFloat(color_uav.Get(), zero);
    context_->GenerateMips(color_srv.Get());
    // Field passes (b11 carries the grid; t29 the area classes).
    {
        GroundCoverConstants grid{};
        grid.grid[0] = float(tiles_x); grid.grid[1] = float(tiles_y);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(hr = context_->Map(gc_frame_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return hr;
        std::memcpy(mapped.pData, &grid, sizeof(grid)); context_->Unmap(gc_frame_constants_.Get(), 0);
    }
    ID3D11ShaderResourceView* grids[3]{area, height, ground};
    context_->CSSetShaderResources(29, 3, grids);
    context_->CSSetShaderResources(41, 1, &sea);
    context_->CSSetShaderResources(43, 1, &type);
    context_->CSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
    ID3D11UnorderedAccessView* none[1]{};
    context_->CSSetShader(gc_fields_cs_.Get(), nullptr, 0);
    context_->CSSetUnorderedAccessViews(3, 1, fields_uav.GetAddressOf(), nullptr);
    context_->Dispatch(dispatch_groups(tiles_x * 2, 8), dispatch_groups(tiles_y * 2, 8), 1);
    context_->CSSetUnorderedAccessViews(3, 1, none, nullptr);
    ID3D11ShaderResourceView* nulls[15]{};
    context_->CSSetShaderResources(29, 15, nulls);
    return S_OK;
}

// One atlas material's tiles into a colour map (gcPaintCS).
HRESULT Renderer::dispatch_ground_cover_paint(ID3D11ShaderResourceView* tiles, ID3D11ShaderResourceView* atlas,
    ID3D11UnorderedAccessView* color, std::uint32_t material, UINT tiles_x, UINT tiles_y, UINT texels) noexcept {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(gc_paint_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) return hr;
    const std::uint32_t values[4]{material, tiles_x, tiles_y, texels};
    std::memcpy(mapped.pData, values, sizeof(values)); context_->Unmap(gc_paint_constants_.Get(), 0);
    ID3D11ShaderResourceView* srvs[2]{tiles, atlas};
    context_->CSSetShaderResources(38, 2, srvs);
    context_->CSSetConstantBuffers(13, 1, gc_paint_constants_.GetAddressOf());
    context_->CSSetSamplers(8, 1, gc_clamp_.GetAddressOf());
    context_->CSSetShader(gc_paint_cs_.Get(), nullptr, 0);
    context_->CSSetUnorderedAccessViews(3, 1, &color, nullptr);
    context_->Dispatch(dispatch_groups(tiles_x * texels, 8), dispatch_groups(tiles_y * texels, 8), 1);
    ID3D11UnorderedAccessView* none = nullptr; context_->CSSetUnorderedAccessViews(3, 1, &none, nullptr);
    ID3D11ShaderResourceView* nulls[2]{}; context_->CSSetShaderResources(38, 2, nulls);
    return S_OK;
}

// Per terrain source: shore/swamp/snow fields from the shared area classes,
// tile atlas descriptors and an empty colour map that is painted as the
// game's atlases become available.
HRESULT Renderer::update_ground_cover_maps(const AmbientWorldSource& inputs) noexcept try {
    const auto& terrain = *inputs.terrain;
    const UINT tiles_x = ambient_tiles_x_, tiles_y = ambient_tiles_y_;
    HRESULT hr = S_OK;
    if (gc_map_generation_ != ambient_map_generation_) {
        gc_fields_srv_.Reset(); gc_color_.Reset(); gc_color_srv_.Reset(); gc_color_uav_.Reset(); gc_tiles_srv_.Reset();
        gc_material_state_.clear(); gc_bark_srv_.Reset(); gc_stone_srv_.Reset(); gc_trees_srv_.Reset(); gc_map_.reset();
        gc_map_generation_ = ambient_map_generation_;
        gc_color_unpainted_ = true; gc_paint_failure_ = nullptr;
        gc_trail_recovery_ = 0; // another map: no previous trail state is read again
        // Fields per metre from the water line and a per-tile sea mask: open
        // water connected to the map edge and large (a lake or river is not
        // the sea). Built from the shared area classes' CPU grid; temporary.
        ComPtr<ID3D11ShaderResourceView> sea_srv;
        if (FAILED(hr = make_sea_srv(device_.Get(), ambient_area_, tiles_x, tiles_y,
                liquid_surf_map_takes_sea(ambient_map_name_, liquid_lake_maps()), sea_srv))) return hr;
        std::vector<std::uint8_t> used;
        try {
            const auto tiles = ground_cover_tiles(terrain, tiles_x, tiles_y, used);
            ComPtr<ID3D11Buffer> buffer;
            if (FAILED(hr = make_buffer(device_.Get(), UINT(tiles.size() * sizeof(GcTileGpu)), D3D11_BIND_SHADER_RESOURCE,
                    D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GcTileGpu), tiles.data(), buffer, D3D11_USAGE_IMMUTABLE)) ||
                FAILED(hr = make_structured_srv(device_.Get(), buffer.Get(), UINT(tiles.size()), gc_tiles_srv_))) return hr;
        } catch (...) { return E_OUTOFMEMORY; }
        try { gc_material_state_.assign(used.begin(), used.end()); } catch (...) { return E_OUTOFMEMORY; }
        if (FAILED(hr = build_ground_cover_surfaces(ambient_area_srv_.Get(), ambient_height_srv_.Get(), ambient_ground_srv_.Get(),
                ambient_type_srv_.Get(), sea_srv.Get(), tiles_x, tiles_y, 4, gc_fields_srv_, gc_color_, gc_color_srv_, gc_color_uav_)))
            return hr;
        gc_paint_retry_frame_ = 0;
    }
    // The game's bark and stone art, when this map's objects use it.
    if (inputs.map && inputs.map != gc_map_.lock()) {
        // Temporary cold CPU grid; only its small GPU texture survives upload.
        const auto trees = ground_cover_trees(*inputs.map, tiles_x, tiles_y);
        gc_tree_mask_.assign(trees.size(), 0); ++gc_tree_epoch_;
        for (std::size_t t = 0; t < trees.size(); ++t)
            for (unsigned k = 0; k < 4; ++k) if (trees[t][k]) gc_tree_mask_[t] |= std::uint8_t(1u << k);
        D3D11_TEXTURE2D_DESC td{};td.Width=tiles_x;td.Height=tiles_y;td.MipLevels=td.ArraySize=1;
        td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_IMMUTABLE;td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initial{trees.data(),tiles_x*4,0};ComPtr<ID3D11Texture2D> texture;
        if (FAILED(hr=device_->CreateTexture2D(&td,&initial,&texture)) ||
            FAILED(hr=device_->CreateShaderResourceView(texture.Get(),nullptr,&gc_trees_srv_))) return hr;
        gc_map_ = inputs.map;
        const auto art = [&](const char* name, ComPtr<ID3D11ShaderResourceView>& srv) {
            srv.Reset();
            for (const auto& [key, texture] : inputs.map->textures) {
                const auto folded = lower_name(key);
                if (!texture || !art_texture_matches(folded, name, texture->width, texture->height) || !texture->source ||
                    texture->mips.empty() || texture->mips.size() > 16) continue;
                std::array<NativeOwnedTextureMip, 16> mips{};
                bool valid = true;
                for (std::size_t mip = 0; mip < texture->mips.size(); ++mip) {
                    const auto& m = texture->mips[mip];
                    if (m.byte_offset > texture->source->size() || m.bytes > texture->source->size() - m.byte_offset) { valid = false; break; }
                    mips[mip] = {texture->source->data() + m.byte_offset, m.width, m.height, m.bytes};
                }
                if (!valid) continue;
                NativeOwnedTextureView view{};
                view.value_source = static_cast<std::uint32_t>(texture->value_source) + 1;
                view.identity = texture->value_source == TextureValueSource::archive ? 1 : texture->value_serial;
                view.generation = 1; view.resource = texture->value_source == TextureValueSource::archive ? &texture->identity : nullptr;
                switch (texture->format) {
                case MmpFormat::dxt1: view.format = NativeOwnedTextureFormat::dxt1; break;
                case MmpFormat::dxt3: view.format = NativeOwnedTextureFormat::dxt3; break;
                case MmpFormat::dxt5: view.format = NativeOwnedTextureFormat::dxt5; break;
                case MmpFormat::rgb565: view.format = NativeOwnedTextureFormat::rgb565; break;
                case MmpFormat::argb1555: view.format = NativeOwnedTextureFormat::argb1555; break;
                case MmpFormat::argb4444: view.format = NativeOwnedTextureFormat::argb4444; break;
                default: view.format = NativeOwnedTextureFormat::argb8888; break;
                }
                view.mips = mips.data(); view.mip_count = static_cast<std::uint32_t>(texture->mips.size());
                view.opaque_mips = texture->opaque_mips;
                std::uint64_t backing = 0;
                if (SUCCEEDED(get_native_owned_texture(view, srv, backing, nullptr))) return;
                srv.Reset();
            }
        };
        art("tree02", gc_bark_srv_);
        art("stone02", gc_stone_srv_);
        for (unsigned k = 0; k < gc_plant_srv_.size(); ++k) art(desert_plants::kPlantAtlas[k + 1], gc_plant_srv_[k]);
        static bool bark_missing_reported = false;
        if (!gc_bark_srv_ && !bark_missing_reported) {
            bark_missing_reported = true;
            bridge_append_probe_event("ground_cover_bark_unavailable",
                "tree02 unavailable or upload rejected; wood is magenta until its atlas is published");
        }
    }
    // Paint every material whose atlas is loaded; retry the rest now and then.
    if (!gc_material_state_.empty() && native_frame_index_ >= gc_paint_retry_frame_) {
        // Every frame while the loading screen is held, else now and then.
        gc_paint_retry_frame_ = native_frame_index_ + (load_reveal_holding_ ? 1 : 30);
        bool painted = false, pending = false;
        for (std::uint32_t material = 0; material < gc_material_state_.size(); ++material) {
            if (gc_material_state_[material] != 1) continue;
            std::shared_ptr<const OwnedVisualSurface> surface;
            ComPtr<ID3D11ShaderResourceView> atlas;std::uint64_t backing = 0;
            NativeOwnedTextureView view{};
            const char* failure = nullptr;
            if (bridge_terrain_atlas(material, surface, &failure)) {
                view.identity = surface->id; view.generation = surface->generation; view.surface = surface.get();
            }
            if (surface && FAILED(get_native_owned_texture(view, atlas, backing, nullptr))) failure = "terrain atlas upload failed";
            if (!surface || !atlas) { if (!pending) gc_paint_failure_ = failure; pending = true; continue; }
            if (FAILED(hr = dispatch_ground_cover_paint(gc_tiles_srv_.Get(), atlas.Get(), gc_color_uav_.Get(), material,
                    tiles_x, tiles_y, 4))) return hr;
            gc_material_state_[material] = 2; painted = true;
        }
        if (painted) { context_->GenerateMips(gc_color_srv_.Get()); gc_color_unpainted_ = false; gc_painted_frame_ = native_frame_index_; }
        if (!pending) { gc_material_state_.clear(); gc_tiles_srv_.Reset(); } // complete: descriptors released
    }
    update_ground_cover_terrain2();
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }

// Neighbour-map cover inputs, once per uploaded neighbour (render thread,
// while its decoded map is still alive): the shared grids, sea mask, trees
// map and tile atlas cells go to immutable GPU textures; the CPU values die
// here. Fields and the colour map follow on the first cover frame with the
// pipeline ready (prepare_ground_cover_neighbour). Contact shares these inputs.
void Renderer::add_ground_cover_neighbour(const NeighbourPiece& upload,
    const std::array<float,16>& active_to_world,UINT contact_map) noexcept {
    const bool tile_blend = configured_integer(debug_overlay_.config(), "terrain_blend", 1) > 0;
    if (!device_ ||
        (configured_integer(debug_overlay_.config(), "ground_cover", 2) <= 0 &&
         configured_floating_point(debug_overlay_.config(), "contact_blend", .7f) <= 0 && !tile_blend)) return;
    const auto report = [&](const char* text) {
        char line[224]; std::snprintf(line, sizeof(line), "map=%s ground_cover=%s", upload.selection.placement.mpr.c_str(), text);
        bridge_neighbour_diagnostic(line);
    };
    try {
        GcNeighbour n;n.contact_map=contact_map;n.face_grid=upload.face_grid;
        n.name = lower_name(upload.selection.placement.mpr);
        if (!neighbour_cover_origin(active_to_world, upload.selection.x, upload.selection.y, n.origin))
            return report("omitted reason=placement_not_translation");
        n.layout_origin = {neighbour_layout_tile_origin(upload.selection.placement.x), neighbour_layout_tile_origin(upload.selection.placement.y)};
        // The stream computed the CPU inputs after the weld (ground_cover_neighbour.h).
        const auto& inputs = upload.ground_cover;
        if (!inputs) return report("omitted reason=cpu_allocation");
        if (!inputs->grids_valid) return report("omitted reason=empty_terrain");
        const auto& grids = inputs->grids;
        n.tiles_x = grids.tiles_x; n.tiles_y = grids.tiles_y;
        // Its decoded terrain's vertex heights every 2 m (its own frame): the
        // ground of the world bounce volume (compose_cave_world), whatever the
        // cover and blend options build.
        {const auto& h=grids.height;const UINT vx=n.tiles_x*2u+1u;
         if(h.size()==std::size_t(vx)*(n.tiles_y*2u+1u)){
          n.bounce_heights.resize(std::size_t(n.tiles_x+1u)*(n.tiles_y+1u));
          for(UINT j=0;j<=n.tiles_y;++j)for(UINT i=0;i<=n.tiles_x;++i)
           n.bounce_heights[std::size_t(j)*(n.tiles_x+1u)+i]=h[std::size_t(2u*j)*vx+2u*i];}}
        n.fog_band = {active_to_world[3] + float(upload.fog_edges.x0), active_to_world[7] + float(upload.fog_edges.y0),
                      active_to_world[3] + float(upload.fog_edges.x1), active_to_world[7] + float(upload.fog_edges.y1)};
        n.lowest = inputs->lowest; n.highest = inputs->highest;
        const UINT tx = n.tiles_x, ty = n.tiles_y, vx = tx * 2 + 1, vy = ty * 2 + 1;
        // Sand-family tiles for the beach rules join n.type once this
        // neighbour's tile families load; ETERRTYPE sand only until then.
        if (inputs->families_valid) {
            // Loaded by the stream: a job that is ready at once.
            std::promise<TerrainTileFamilies> loaded;
            loaded.set_value(inputs->families);
            n.families = TileFamiliesJob(loaded.get_future(), nullptr);
            n.base_slots = inputs->base_slots; n.slot_types = inputs->slot_types;
        }
        else report("beach_sand=terrain_type_only reason=no_resource_mounts");
        const auto& used = inputs->used;
        const auto& tiles = inputs->tiles;
        if (n.families.valid()) n.base_lanes = inputs->base_lanes;
        const auto& trees = inputs->trees;
        n.tile_classes.resize(std::size_t(tx) * ty);
        for (std::size_t t = 0; t < n.tile_classes.size(); ++t) {
            std::uint32_t channels = 0;
            for (unsigned k = 0; k < 4; ++k) if (t < trees.size() && trees[t][k]) channels |= 1u << k;
            n.tile_classes[t] = std::uint32_t(grids.area[t]) | (std::uint32_t(grids.types[t]) << 8) | (channels << 16);
        }
        ComPtr<ID3D11Buffer> tile_buffer;
        if (FAILED(make_grid_srv(device_.Get(), tx, ty, DXGI_FORMAT_R8_UINT, grids.area.data(), tx, n.area)) ||
            FAILED(make_grid_srv(device_.Get(), tx, ty, DXGI_FORMAT_R8_UINT, grids.types.data(), tx, n.type)) ||
            FAILED(make_grid_srv(device_.Get(), vx, vy, DXGI_FORMAT_R32_FLOAT, grids.height.data(), vx * 4, n.height)) ||
            FAILED(make_grid_srv(device_.Get(), vx, vy, DXGI_FORMAT_R32_FLOAT, grids.ground.data(), vx * 4, n.ground)) ||
            FAILED(make_grid_srv(device_.Get(), tx, ty, DXGI_FORMAT_R8G8B8A8_UNORM, trees.data(), tx * 4, n.trees)) ||
            FAILED(make_sea_srv(device_.Get(), grids.area, tx, ty, liquid_surf_map_takes_sea(n.name, liquid_lake_maps()), n.sea)) ||
            FAILED(make_buffer(device_.Get(), UINT(tiles.size() * sizeof(GcTileGpu)), D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GcTileGpu), tiles.data(), tile_buffer, D3D11_USAGE_IMMUTABLE)) ||
            FAILED(make_structured_srv(device_.Get(), tile_buffer.Get(), UINT(tiles.size()), n.tiles)))
            return report("omitted reason=grid_upload_failed");
        // The neighbour terrain's own atlas pages, as its terrain draws use
        // them (same view, so the owned texture pool returns the same SRV).
        n.atlases.resize(used.size());
        UINT missing = 0;
        std::vector<NativeOwnedTextureMip> page_mips;
        for (std::size_t material = 0; material < used.size(); ++material) {
            if (!used[material]) continue;
            const auto texture = material < inputs->atlas_textures.size() ? inputs->atlas_textures[material] : UINT32_MAX;
            if (texture >= upload.textures.size()) { ++missing; continue; }
            const NativeOwnedTextureView view = neighbour_piece_texture_view(upload.textures[texture], page_mips);
            std::uint64_t backing = 0;
            if (FAILED(get_native_owned_texture(view, n.atlases[material], backing, nullptr, true))) { n.atlases[material].Reset(); ++missing; }
        }
        if(configured_floating_point(debug_overlay_.config(),"contact_blend",.7f)>0||
           configured_integer(debug_overlay_.config(),"ground_cover",2)>0||tile_blend){
            if(FAILED(build_contact_tiles(inputs->contact_tiles,inputs->contact_used,tx,ty,n.contact,&n.contact_rows)))return report("contact omitted reason=tile_upload_failed");
            // The neighbour's terrain draws read this grid (terrain cliffs and
            // the material blend at its own origin), so it carries the blend
            // half like the active map's: no material until the families load.
            if(!n.contact_rows.empty()){
                auto grid=n.contact_rows;
                grid.resize(grid.size()*2,std::array<std::uint32_t,4>{~0u,~0u,0u,~0u});
                if(FAILED(make_grid_srv(device_.Get(),tx,ty*2,DXGI_FORMAT_R32G32B32A32_UINT,grid.data(),tx*16u,n.contact.tiles)))
                    return report("contact omitted reason=tile_upload_failed");
                n.contact.tiles_serial=++terrain2_tiles_serials_;
                if(tile_blend&&n.families.valid()&&inputs->tiles_per_texture_side==8&&inputs->blend_input)
                    n.blend_input=inputs->blend_input;
                else std::vector<std::array<std::uint32_t,4>>().swap(n.contact_rows);
            }
            for(UINT material=0;material<n.atlases.size()&&material<contact_blend_max_materials;++material){
                if(!n.atlases[material]||!(n.contact.pending&(std::uint64_t{1}<<material)))continue;
                ComPtr<ID3D11Resource> resource;n.atlases[material]->GetResource(&resource);
                ComPtr<ID3D11Texture2D> texture;
                D3D11_SHADER_RESOURCE_VIEW_DESC desc{};n.atlases[material]->GetDesc(&desc);
                char detail[160]{};
                if(FAILED(resource.As(&texture))||desc.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D){report("contact omitted reason=atlas_copy_failed");continue;}
                // A page the atlas cannot take (format, or size without the
                // atlas-size mip) is named, as the active map's path names it.
                if(copy_contact_atlas(texture.Get(),0,material,n.contact,detail,sizeof(detail))!=S_OK){
                    char line[256];std::snprintf(line,sizeof(line),"map=%s contact art omitted for one material (%s)",n.name.c_str(),detail[0]?detail:"copy failed");
                    bridge_neighbour_diagnostic(line);
                }
            }
        }
        // Resident after preparation: grids, trees, fields (per metre) and the
        // colour map (2 texels per tile, mips). Sea, tiles and atlas
        // references are released once painted.
        const std::uint64_t t = std::uint64_t(tx) * ty, v = std::uint64_t(vx) * vy;
        n.bytes = t * 2 + v * 8 + t * 4 + t * 4 * 4 + t * 4 * 4 * 4 / 3;
        if (missing) {
            char text[96]; std::snprintf(text, sizeof(text), "partial unpainted_materials=%u (cover absent there)", missing);
            report(text);
        }
        gc_neighbours_.push_back(std::move(n));
    } catch (...) { report("omitted reason=cpu_allocation"); }
}

bool Renderer::apply_neighbour_tile_families(GcNeighbour& n) noexcept try {
    if (!n.families.ready()) return false;
    const auto families = n.families.get();
    const auto sand = terrain_tile_sand_slots(families);
    const auto bare = terrain_tile_bare_corners(families);
    const auto count = std::count(sand.begin(), sand.end(), true);
    ComPtr<ID3D11ShaderResourceView> type;
    if (!d3d12_ && (count || std::any_of(bare.begin(), bare.end(), [](std::uint8_t m) { return m != 0; }))) {
        const auto types = ambient::terrain_cover_types(n.base_slots, n.base_lanes, n.slot_types, sand, bare);
        if (SUCCEEDED(make_grid_srv(device_.Get(), n.tiles_x, n.tiles_y, DXGI_FORMAT_R16_UINT, types.data(), n.tiles_x * 2, type)))
            n.type = type;
    }
    ++n.type_epoch; // its placement cache regenerates with the families
    char line[320]; std::snprintf(line, sizeof(line), "map=%s ground_cover_beach_sand=%s sand_slots=%lld (%s)", n.name.c_str(),
        type ? "terrain_type_or_family" : "terrain_type_only", static_cast<long long>(count), families.source.c_str());
    bridge_neighbour_diagnostic(line);
    std::vector<std::uint16_t>().swap(n.base_slots); std::vector<std::uint32_t>().swap(n.slot_types);
    std::vector<std::uint8_t>().swap(n.base_lanes);
    // Terrain material blend: the neighbour's own families and plain cells
    // in the blend half of its contact grid (the same rows the active map
    // builds; update_terrain_tile_blend_seams). Without them its transitions
    // keep their tile art.
    if (n.blend_input && n.contact_rows.size() == std::size_t(n.tiles_x) * n.tiles_y) {
        const auto& input = *n.blend_input;
        if (families.signatures.size() == input.slots && input.tiles_x == n.tiles_x && input.tiles_y == n.tiles_y) {
            n.blend_vertex = owned_terrain_tile_vertex_families(input, families);
            n.blend_drawable = owned_terrain_tile_blend_drawable(input, families);
            n.blend_families = std::make_shared<const TerrainTileFamilies>(families);
            return true;
        }
        char text[320];
        std::snprintf(text, sizeof(text), "map=%s terrain_tile_blend=omitted reason=no_families (%s)", n.name.c_str(), families.source.c_str());
        bridge_neighbour_diagnostic(text);
    }
    n.blend_input.reset(); std::vector<std::array<std::uint32_t,4>>().swap(n.contact_rows);
    return false;
} catch (...) {
    n.blend_input.reset(); std::vector<std::array<std::uint32_t,4>>().swap(n.contact_rows);
    n.blend_families.reset(); n.blend_vertex.clear(); n.blend_drawable.clear();
    bridge_neighbour_diagnostic("neighbour tile families could not be applied; its transitions keep their tile art");
    return false;
}

// Each neighbour's families as soon as they load, then the shared edges once
// for all of them: a rebuild after each one built every touching map again.
// Under the load picture that waits for the last neighbour (the reveal waits
// for it too, and settles frames past it); in play each frame's arrivals join.
void Renderer::apply_neighbour_tile_families() noexcept {
    for (auto& n : gc_neighbours_) tile_blend_seams_waiting_ = apply_neighbour_tile_families(n) || tile_blend_seams_waiting_;
    if (!tile_blend_seams_waiting_ || (load_reveal_holding_ && !neighbour_client_settled(neighbours_.epoch))) return;
    tile_blend_seams_waiting_ = false;
    update_terrain_tile_blend_seams();
}

void Renderer::update_terrain_tile_blend_seams() noexcept try {
    // Every map whose blend inputs are in: the active map, then the
    // neighbours. placed: its layout tile origin is known, so it shares edges.
    struct Map {
        std::string name; long long x = 0, y = 0; UINT w = 0, h = 0; bool placed = false;
        const TerrainTileFamilies* families = nullptr; const TerrainTileBlendInput* input = nullptr;
        const std::vector<std::uint32_t>* vertex = nullptr; std::vector<std::uint32_t>* edge = nullptr;
        const std::set<std::string>* drawable = nullptr;
        const std::vector<std::array<std::uint32_t,4>>* contact = nullptr;
        bool built = false; GcNeighbour* neighbour = nullptr; ContactBlendMaps* maps = nullptr;
    };
    std::vector<Map> maps;
    if (tile_blend_input_ && contact_tile_rows_.size() == std::size_t(contact_tiles_x_) * contact_tiles_y_ &&
        tile_blend_input_->tiles_x == contact_tiles_x_ && tile_blend_input_->tiles_y == contact_tiles_y_) {
        Map m; m.name = terrain_layout_name_; m.placed = !m.name.empty();
        m.x = std::llround(terrain_layout_origin_[0] * .5); m.y = std::llround(terrain_layout_origin_[1] * .5);
        m.w = contact_tiles_x_; m.h = contact_tiles_y_; m.families = &tile_families_; m.input = tile_blend_input_.get();
        m.vertex = &tile_blend_vertex_; m.edge = &tile_blend_edge_; m.drawable = &tile_blend_drawable_; m.contact = &contact_tile_rows_; m.built = tile_blend_rows_;
        m.maps = &contact_maps_;
        maps.push_back(std::move(m));
    }
    for (auto& n : gc_neighbours_) {
        if (!n.blend_input || !n.blend_families || n.blend_vertex.empty()) continue;
        Map m; m.name = neighbour_map_name(n.name); m.placed = true;
        m.x = std::llround(n.layout_origin[0] * .5); m.y = std::llround(n.layout_origin[1] * .5);
        m.w = n.tiles_x; m.h = n.tiles_y; m.families = n.blend_families.get(); m.input = n.blend_input.get();
        m.vertex = &n.blend_vertex; m.edge = &n.blend_edge; m.drawable = &n.blend_drawable; m.contact = &n.contact_rows; m.built = n.blend_rows; m.neighbour = &n; m.maps = &n.contact;
        maps.push_back(std::move(m));
    }
    // Seam margin (terrain_tile_seam_margin): the cells of the adjoining
    // maps' vertices kTerrainTileSeamMargin rings beyond each edge another
    // map continues, so the field runs across the edge from both maps'
    // vertices instead of narrowing to the edge row (save1162 zone3obr: the
    // narrowed field drew the path's boundary as a straight line parallel to
    // the x=352 edge). A vertex whose family this map has no cell of keeps
    // terrain_tile_blend_none (the shader reads the edge vertex there).
    const auto seam_margin = [&](const Map& self, const std::map<std::uint32_t, std::uint32_t>& cells,
                                 std::vector<std::uint16_t>& margin, std::uint32_t& sides) {
        margin.clear(); sides = 0;
        if (!self.placed || cells.empty()) return;
        std::map<std::string, std::uint32_t> ids;
        for (const auto& [id, name] : self.families->names) ids.emplace(name, id);
        const long long R = kTerrainTileSeamMargin, W = self.w, H = self.h;
        if (!terrain_tile_seam_margin_fits(self.w, self.h)) return;
        margin.assign(terrain_tile_seam_margin_count(self.w, self.h), std::uint16_t(terrain_tile_blend_none));
        const auto put = [&](std::size_t i, long long vx, long long vy, std::uint32_t side) {
            const long long X = self.x + vx, Y = self.y + vy;
            for (const auto& o : maps) {
                if (&o == &self || !o.placed || X < o.x || Y < o.y || X > o.x + o.w || Y > o.y + o.h) continue;
                sides |= 1u << side;
                const std::uint32_t f = (*o.vertex)[std::size_t(Y - o.y) * (o.w + 1) + std::size_t(X - o.x)];
                const auto name = o.families->names.find(f);
                if (!f || name == o.families->names.end()) return;
                const auto id = ids.find(name->second);
                if (id == ids.end()) return;
                const auto cell = cells.find(id->second);
                if (cell != cells.end()) margin[i] = std::uint16_t(cell->second);
                return;
            }
        };
        // Order (terrain_tile_seam_margin_count): the y<0 rings, the y>h rings (x from
        // -R to w+R), then the x<0 rings, the x>w rings (y from 0 to h);
        // ring r (1..R) is r vertices out.
        std::size_t i = 0;
        for (std::uint32_t side = 2; side < 4; ++side)
            for (long long r = 1; r <= R; ++r)
                for (long long vx = -R; vx <= W + R; ++vx, ++i) put(i, vx, side == 2 ? -r : H + r, side);
        for (std::uint32_t side = 0; side < 2; ++side)
            for (long long r = 1; r <= R; ++r)
                for (long long vy = 0; vy <= H; ++vy, ++i) put(i, side == 0 ? -r : W + r, vy, side);
    };
    // Two passes: a map's cells are known once its rows were built, and the
    // maps beside it need them for their entries.
    for (int pass = 0; pass < 2; ++pass)
    for (auto& self : maps) {
        // Its edge families: on each perimeter vertex other placed maps also
        // hold, the vertex family of the first of those maps (itself
        // included) by name whose family every one of them can draw.
        std::vector<std::uint32_t> edge;
        std::size_t shared = 0;
        if (self.placed) {
            std::map<std::string, std::uint32_t> ids;
            for (const auto& [id, name] : self.families->names) ids.emplace(name, id);
            std::vector<const Map*> here;
            const auto visit = [&](UINT vx, UINT vy) {
                const long long X = self.x + vx, Y = self.y + vy;
                here.assign(1, &self);
                for (const auto& o : maps)
                    if (&o != &self && o.placed && X >= o.x && Y >= o.y && X <= o.x + o.w && Y <= o.y + o.h) here.push_back(&o);
                if (here.size() < 2) return;
                ++shared;
                std::sort(here.begin(), here.end(), [](const Map* a, const Map* b) { return a->name < b->name; });
                const std::string* chosen = nullptr; const std::string* first_name = nullptr;
                for (const Map* c : here) {
                    const std::uint32_t f = (*c->vertex)[std::size_t(Y - c->y) * (c->w + 1) + std::size_t(X - c->x)];
                    const auto name = c->families->names.find(f);
                    if (!f || name == c->families->names.end()) continue;
                    if (!first_name) first_name = &name->second;
                    if (std::all_of(here.begin(), here.end(), [&](const Map* m) { return m->drawable->count(name->second) != 0; })) {
                        chosen = &name->second; break;
                    }
                }
                if (!chosen) {
                    // No family every map here can draw: each keeps its own.
                    if (first_name && tile_blend_seam_unmatched_.insert(self.name + "/" + *first_name).second) {
                        char text[320];
                        std::snprintf(text, sizeof(text), "map=%s terrain_tile_seam no_common_family first=\"%s\" from=%s; the maps keep their own families there",
                            self.name.c_str(), first_name->c_str(), here.front()->name.c_str());
                        bridge_neighbour_diagnostic(text);
                    }
                    return;
                }
                const auto id = ids.find(*chosen);
                if (id == ids.end()) return; // drawable here, so named in its profile
                if (edge.empty()) edge.assign(std::size_t(self.w + 1) * (self.h + 1), 0u);
                edge[std::size_t(vy) * (self.w + 1) + vx] = id->second;
            };
            for (UINT vx = 0; vx <= self.w; ++vx) { visit(vx, 0); visit(vx, self.h); }
            for (UINT vy = 1; vy < self.h; ++vy) { visit(0, vy); visit(self.w, vy); }
        }
        // Terrain 2.0: every map resolves only its own materials, no edge
        // family taken by name from another map (its border band mixes the
        // maps' finished results instead, terrain2.hlsl terrain2Color).
        if (tile_blend_own_edges_) edge.clear();
        std::vector<std::uint16_t> margin;
        std::uint32_t margin_sides = 0;
        seam_margin(self, self.maps->cells, margin, margin_sides);
        if (self.built && edge == *self.edge && margin == self.maps->seam_margin && margin_sides == self.maps->seam_margin_sides &&
            self.maps->rows_own == tile_blend_own_edges_) continue;
        std::size_t blended = 0, plain = 0, bed = 0;
        std::set<std::uint32_t> unmatched, borrowed;
        std::vector<std::uint32_t> fold_table;
        const auto rows_start = std::chrono::steady_clock::now();
        std::map<std::uint32_t, std::uint32_t> cells;
        // The original contact rows remain the placed art/UV authority.
        // Decode adds this generation's effective corner policy only to the
        // uploaded copy; the slice remains in w's low byte.
        std::vector<std::array<std::uint32_t,4>> grid(*self.contact);
        const auto rows = owned_terrain_tile_blend_rows(*self.input, *self.families, edge, blended, plain, bed, unmatched, fold_table, borrowed, &cells,
            tile_blend_own_edges_, &grid);
        const double rows_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rows_start).count();
        for (const auto f : self.families->preserve_authored) {
            const auto cell = cells.find(f);
            if (cell == cells.end() || (cell->second != terrain_tile_blend_none && ((cell->second >> 6) & 63u) != terrain_tile_fold_page)) continue;
            if (!tile_blend_seam_unmatched_.insert(self.name + "/authored/" + std::to_string(f)).second) continue;
            const auto name = self.families->names.find(f);
            const std::string family = name != self.families->names.end() ? name->second : std::to_string(f);
            const std::string text = "map=" + self.name + " preserveAuthored unsupported_family=\"" + family +
                "\" familyId=" + std::to_string(f) + " reason=no_own_plain_source_on_drawn_atlas_page; contribution omitted/marker";
            if (self.neighbour) bridge_neighbour_diagnostic(text.c_str());
            else bridge_append_probe_event("terrain_tile_blend", text.c_str());
        }
        // Families with neither a plain slot nor a transition quadrant of their
        // own still borrow another family's art: once per map and family.
        for (const auto f : borrowed) {
            const auto name = self.families->names.find(f);
            const std::string family = name != self.families->names.end() ? name->second : std::to_string(f);
            if (!tile_blend_seam_unmatched_.insert(self.name + "/borrow/" + family).second) continue;
            char text[320];
            std::snprintf(text, sizeof(text), "%s%s terrain_tile_blend borrowed_family=\"%s\" reason=no_plain_or_transition_slot",
                self.neighbour ? "map=" : "", self.neighbour ? self.name.c_str() : "active", family.c_str());
            if (self.neighbour) bridge_neighbour_diagnostic(text);
            else bridge_append_probe_event("terrain_tile_blend", text);
        }
        for (const auto f : unmatched) {
            const auto name = self.families->names.find(f);
            const std::string family = name != self.families->names.end() ? name->second : std::to_string(f);
            if (!tile_blend_seam_unmatched_.insert(self.name + "/" + family).second) continue;
            char text[320];
            std::snprintf(text, sizeof(text), "map=%s terrain_tile_seam unmatched_family=\"%s\" reason=no_plain_cell; its own family stays",
                self.name.c_str(), family.c_str());
            bridge_neighbour_diagnostic(text);
        }
        // The margin from this build's cells (the check above used the
        // previous ones; the second pass catches a difference).
        seam_margin(self, cells, margin, margin_sides);
        grid.insert(grid.end(), rows.begin(), rows.end());
        // The seam margin rows (kTerrainTileSeamMarginRows, two cells a
        // lane), then one more row: the folded cells' table
        // (terrain_tile_fold_cells, at most one entry a column) with the
        // margin's sides in column 0's y. The shader's row count
        // h*2+margin rows+1 gives h (contactBlendTileRows).
        const std::size_t margin_at = grid.size();
        grid.resize(grid.size() + std::size_t(self.w) * kTerrainTileSeamMarginRows, std::array<std::uint32_t,4>{});
        for (std::size_t i = 0; i < margin.size(); ++i) {
            auto& lane = grid[margin_at + i / 8][(i / 2) % 4];
            lane = (i & 1) ? (lane & 0xffffu) | (std::uint32_t(margin[i]) << 16) : (lane & 0xffff0000u) | margin[i];
        }
        const std::size_t fold_at = grid.size();
        grid.resize(grid.size() + self.w, std::array<std::uint32_t,4>{});
        for (std::size_t i = 0; i < fold_table.size() && i < self.w; ++i)
            grid[fold_at + i][0] = fold_table[i];
        if (self.w) grid[fold_at][1] = margin.empty() ? 0u : margin_sides;
        ComPtr<ID3D11ShaderResourceView> tiles;
        D3D12TextureRef tiles12;
        const UINT grid_rows = self.h * 2 + kTerrainTileSeamMarginRows + 1;
        const bool ok = d3d12_
            ? SUCCEEDED(d3d12_->create_texture(self.w, grid_rows, DXGI_FORMAT_R32G32B32A32_UINT, tiles12)) &&
              SUCCEEDED(d3d12_->write_texture(*tiles12, RECT{0, 0, LONG(self.w), LONG(grid_rows)}, grid.data(), self.w * 16u))
            : SUCCEEDED(make_grid_srv(device_.Get(), self.w, grid_rows, DXGI_FORMAT_R32G32B32A32_UINT,
                grid.data(), self.w * 16u, tiles));
        const bool rebuilt = self.built;
        if (ok) {
            *self.edge = std::move(edge);
            self.maps->cells = std::move(cells); self.maps->borrowed = borrowed;
            self.maps->seam_margin = std::move(margin); self.maps->seam_margin_sides = margin_sides;
            self.built = true; self.maps->rows_own = tile_blend_own_edges_;
            auto& contact = self.neighbour ? self.neighbour->contact : contact_maps_;
            if (d3d12_) contact.tiles12 = std::move(tiles12);
            else { contact.tiles = tiles; contact.tiles_serial = ++terrain2_tiles_serials_; }
            if (self.neighbour) self.neighbour->blend_rows = true;
            else tile_blend_rows_ = true;
            update_terrain2_styles(self.neighbour ? self.neighbour->terrain2 : terrain2_map_, *self.families, self.maps->cells, rows, fold_table, grid);
            if (!self.neighbour) update_terrain2_cover_classes(*self.families, contact_maps_.cells, rows, self.w, self.h);
        }
        char text[480];
        std::snprintf(text, sizeof(text), "%s%s terrain_tile_blend=%s %zu of %zu tiles near transitions blend, %zu plain materials, %zu liquid-bed families, shared edge vertices %zu, rows %.2f ms (%s)",
            self.neighbour ? "map=" : "", self.neighbour ? self.name.c_str() : "active", ok ? (rebuilt ? "rebuilt" : "ready") : "omitted reason=grid_upload_failed",
            blended, rows.size(), plain, bed, shared, rows_ms, self.families->source.c_str());
        if (self.neighbour) bridge_neighbour_diagnostic(text);
        else bridge_append_probe_event("terrain_tile_blend", text);
    }
} catch (...) {
    bridge_neighbour_diagnostic("terrain material blend seams could not be updated; the rows keep their previous edge families");
}

HRESULT Renderer::prepare_ground_cover_neighbour(GcNeighbour& n) noexcept {
    ComPtr<ID3D11UnorderedAccessView> color_uav;
    HRESULT hr = build_ground_cover_surfaces(n.area.Get(), n.height.Get(), n.ground.Get(), n.type.Get(), n.sea.Get(),
        n.tiles_x, n.tiles_y, 2, n.fields, n.color_texture, n.color, color_uav);
    if (FAILED(hr)) return hr;
    for (std::size_t material = 0; material < n.atlases.size(); ++material) {
        if (!n.atlases[material]) continue;
        if (FAILED(hr = dispatch_ground_cover_paint(n.tiles.Get(), n.atlases[material].Get(), color_uav.Get(),
                std::uint32_t(material), n.tiles_x, n.tiles_y, 2))) return hr;
    }
    context_->GenerateMips(n.color.Get());
    n.sea.Reset(); n.tiles.Reset(); std::vector<ComPtr<ID3D11ShaderResourceView>>().swap(n.atlases);
    n.prepared = true;
    char line[224]; std::snprintf(line, sizeof(line),
        "map=%s ground_cover=ready gpu_bytes=%llu tiles=%ux%u origin=%.0f,%.0f density=%.1f far_meshes_only=1",
        n.name.c_str(), static_cast<unsigned long long>(n.bytes), n.tiles_x, n.tiles_y, n.origin[0], n.origin[1], kNeighbourCoverDensity);
    bridge_neighbour_diagnostic(line);
    return S_OK;
}


// ---------------------------------------------------------------- placement bounds
namespace {
constexpr UINT kGcCandidateBytes = 48, kGcSurvivorBytes = 80;
// The shader's gcTypeArea (ambient_particles.h area_from_terrain_type).
std::uint32_t gc_type_area(std::uint32_t type) {
    if (type == 0) return 1; if (type == 5 || type == 11) return 2; if (type == 3) return 3;
    if (type == 9 || type == 10 || type == 12) return 4; if (type == 14) return 5; if (type == 6) return 6; if (type == 13) return 7; return 0;
}
// A cell's slot count for one rule at eye distance d (the shader's
// gcCellSlots at its nearest point), plus one slot against float rounding;
// never more than the rule's slots per cell.
UINT gc_slot_count(const GroundCoverRule& r, float density, float distance, float d) {
    const float slots = std::ceil(r.density * density * kCellSize * kCellSize);
    const float lo = r.lod_near * distance, hi = r.lod_far * distance;
    const float t = std::clamp((d - lo) / (hi - lo), 0.f, 1.f);
    const float keep = std::max(r.far_keep, 1 - t * t * (3 - 2 * t));
    return std::min(UINT(std::ceil(slots * keep)) + 1u, UINT(slots));
}
// Slots of one cell at full density over every rule: a round passes its
// split by at most this.
UINT gc_cell_slot_bound(float density) {
    UINT total = 0, clump = 0;
    for (const auto& r : rule_table()) {
        const UINT slots = UINT(std::ceil(r.density * density * kCellSize * kCellSize));
        if (r.flags & rf_desert_clump) clump = std::max(clump, slots); // a cell holds one clump, of one species
        else total += slots;
    }
    return total + clump; // the clump driver rule
}
// Summed-area table of one tile flag, for radius queries.
struct GcTileSums {
    UINT w = 0, h = 0; std::vector<std::uint32_t> sum;
    template <class Flag> void build(const std::vector<std::uint32_t>& tiles, UINT tx, UINT ty, Flag flag) {
        w = tx; h = ty; sum.assign(std::size_t(tx + 1) * (ty + 1), 0);
        for (UINT y = 0; y < ty; ++y) for (UINT x = 0; x < tx; ++x)
            sum[std::size_t(y + 1) * (tx + 1) + x + 1] = (flag(tiles[std::size_t(y) * tx + x]) ? 1u : 0u) +
                sum[std::size_t(y) * (tx + 1) + x + 1] + sum[std::size_t(y + 1) * (tx + 1) + x] - sum[std::size_t(y) * (tx + 1) + x];
    }
    bool any(int x0, int y0, int x1, int y1) const { // tiles [x0, x1] x [y0, y1], clipped
        x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, int(w) - 1); y1 = std::min(y1, int(h) - 1);
        if (x1 < x0 || y1 < y0) return false;
        const auto at = [&](int x, int y) { return sum[std::size_t(y) * (w + 1) + x]; };
        return at(x1 + 1, y1 + 1) - at(x0, y1 + 1) - at(x1 + 1, y0) + at(x0, y0) != 0;
    }
};
std::uint64_t gc_hash(std::uint64_t h, std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }

// Every rule that can place a candidate in a cell, from the map's tiles and
// zone pieces: a superset of the shader's acceptance (zones within 8 m, the
// candidate tile's surface classes, base-type rules, and the fields' reach:
// swamp, water and lava within their accepted distance plus the 1 m field
// texels, tree influence within its bilinear texel). Bounds the stage
// buffers: a rule left out could never have placed there.
std::vector<GcRuleMask> gc_cell_rule_masks(const std::vector<std::uint32_t>& tiles, UINT tiles_x, UINT tiles_y,
                                              const std::vector<std::array<float, 5>>& zones, const float origin[3]) {
    const auto& rules = rule_table();
    const UINT cells_x = (tiles_x + 1) / 2, cells_y = (tiles_y + 1) / 2;
    std::vector<GcRuleMask> masks(std::size_t(cells_x) * cells_y, GcRuleMask{});
    GcTileSums swamp, water, lava, tree[4];
    swamp.build(tiles, tiles_x, tiles_y, [](std::uint32_t v) { return (v & 255u) != 255u && (v & 15u) == 5u; });
    water.build(tiles, tiles_x, tiles_y, [](std::uint32_t v) { return (v & 255u) != 255u && (v & 15u) == 6u; });
    lava.build(tiles, tiles_x, tiles_y, [](std::uint32_t v) { return (v & 255u) != 255u && (v & 15u) == 7u; });
    for (unsigned k = 0; k < 4; ++k) tree[k].build(tiles, tiles_x, tiles_y, [k](std::uint32_t v) { return ((v >> 16) & (1u << k)) != 0; });
    for (UINT cy = 0; cy < cells_y; ++cy) for (UINT cx = 0; cx < cells_x; ++cx) {
        const float lo[2]{cx * kCellSize + origin[0], cy * kCellSize + origin[1]}, hi[2]{lo[0] + kCellSize, lo[1] + kCellSize};
        std::uint32_t cell_zones = 0;
        for (const auto& z : zones)
            // The shader's 8 m, a hair wider against float rounding (a superset stays exact).
            if (hi[0] > z[0] - 8.01f && hi[1] > z[1] - 8.01f && lo[0] < z[2] + 8.01f && lo[1] < z[3] + 8.01f) cell_zones |= 1u << std::uint32_t(z[4]);
        const int tx0 = int(cx) * 2, ty0 = int(cy) * 2;
        GcRuleMask mask{};
        for (std::uint32_t index = 0; index < rules.size(); ++index) {
            const auto& r = rules[index];
            if ((r.zones & cell_zones) == 0) continue;
            const bool underwater = ((r.areas >> 6) & 1u) != 0, beach = r.field == fd_beach;
            bool ok = false;
            for (int dy = 0; dy < 2 && !ok; ++dy) for (int dx = 0; dx < 2 && !ok; ++dx) {
                const int x = tx0 + dx, y = ty0 + dy;
                if (x >= int(tiles_x) || y >= int(tiles_y)) continue;
                const std::uint32_t v = tiles[std::size_t(y) * tiles_x + x], area = v & 255u, type = (v >> 8) & 255u, base = type == 255u ? 255u : (type & 15u);
                bool tile = false;
                if (underwater) tile = area != 255u && ((r.areas >> (area & 15u)) & 1u) != 0;
                else if (base != 255u) {
                    std::uint32_t classes = 1u << gc_type_area(base);
                    if (base == 0 || base == 5 || base == 11) classes |= 1u;  // soil/paving family over a grassy type
                    if (beach) classes |= 1u << 3;                             // sand-family tile
                    classes |= v >> 24;                                        // Terrain 2.0's classes here
                    tile = (r.areas & classes) != 0;
                }
                if ((r.flags & rf_rock) && base != 2 && base != 4 && base != 7 && base != 15) tile = false;
                if (r.mesh == gm_dead_bush && base != 1 && base != 5 && base != 11) tile = false;
                if ((r.flags & rf_snow_pile) && !(r.flags & rf_sand_pile) && base != 9 && base != 12) tile = false;
                if ((r.flags & rf_desert_clump) && (base == 7 || base == 15)) tile = false; // gcDesertBlocked
                ok = tile;
            }
            if (!ok) continue;
            const auto reaches = [&](const GcTileSums& sums, int radius) { return sums.any(tx0 - radius, ty0 - radius, tx0 + 1 + radius, ty0 + 1 + radius); };
            if (r.field == fd_swamp_edge && !reaches(swamp, 4)) continue;
            if ((r.field == fd_beach || r.field == fd_river) && !reaches(water, 5)) continue;
            if (r.field == fd_lava_edge && !reaches(lava, 5)) continue;
            if (r.field == fd_undead && !reaches(tree[3], 2)) continue;
            const float trees = r.near_trees;
            if (trees < 0 && !reaches(tree[1], 2)) continue;
            if (trees == 1 && !reaches(tree[0], 2)) continue;
            if (trees == 3 && !reaches(tree[2], 2)) continue;
            if (trees == 2 && !reaches(tree[1], 2) && !reaches(tree[2], 2)) continue;
            mask[index >> 5] |= 1u << (index & 31u);
        }
        masks[std::size_t(cy) * cells_x + cx] = mask;
    }
    return masks;
}

// Whether a map's cell masks hold any Suslanger clump rule: it then runs the
// GC_DESERT programs (gcClumpCS bake, desert cells, debris and neighbour
// variants); every other map the plain programs.
bool gc_masks_hold_desert(const std::vector<GcRuleMask>& masks) {
    static const GcRuleMask clump = [] {
        GcRuleMask bits{};
        for (std::uint32_t r = 0; r < rule_table().size(); ++r)
            if (rule_table()[r].flags & rf_desert_clump) bits[r >> 5] |= 1u << (r & 31u);
        return bits;
    }();
    for (const auto& mask : masks) for (unsigned w = 0; w < kGcRuleWords; ++w) if (mask[w] & clump[w]) return true;
    return false;
}

// This frame's candidate bound per class over a placement window: every cell
// whose box (the map's lowest and highest ground, the shader's margins) can
// touch the frustum, each rule of its mask at the cell's horizontal distance
// from the eye rounded down to 4 m (never farther than the shader's
// distance, so never fewer slots).
std::array<UINT, 6> gc_window_bounds(const std::vector<GcRuleMask>& masks, UINT cells_x, const float eye[3], int x0, int y0, int x1, int y1,
                                     float low, float high, const float (*planes)[4], const float origin[3], float density, float distance,
                                     const std::array<std::vector<std::uint32_t>, 6>& class_rules) {
    const auto& rules = rule_table();
    std::array<UINT, 6> bounds{};
    if (masks.empty()) return bounds;
    // Each class's rules as mask bits (a rule is listed once, in one class):
    // a cell then visits only its own rules instead of testing every rule of
    // every class (this walk was ~2% of the main thread in a pan sample).
    std::array<GcRuleMask, 6> class_bits{};
    for (unsigned c = 0; c < 6; ++c)
        for (const std::uint32_t r : class_rules[c]) class_bits[c][r >> 5] |= 1u << (r & 31u);
    // Suslanger clump rules: a cell holds one clump of one species, so its
    // bound is their largest slot count, not their sum.
    static const GcRuleMask clump_bits = [] {
        GcRuleMask bits{};
        for (std::uint32_t r = 0; r < rule_table().size(); ++r)
            if (rule_table()[r].flags & rf_desert_clump) bits[r >> 5] |= 1u << (r & 31u);
        return bits;
    }();
    // [band][rule] slot counts depend only on density and distance (the rule
    // table is constant): kept per pair across calls, grown by band on demand.
    // The active map and its neighbours use different densities.
    struct BandTable { float density = -1, distance = -1; std::vector<UINT> table; UINT bands = 0; };
    static thread_local std::array<BandTable, 4> band_tables;
    static thread_local unsigned band_table_next = 0;
    BandTable* cached = nullptr;
    for (auto& entry : band_tables)
        if (std::memcmp(&entry.density, &density, sizeof(float)) == 0 && std::memcmp(&entry.distance, &distance, sizeof(float)) == 0) { cached = &entry; break; }
    if (!cached) {
        cached = &band_tables[band_table_next++ % band_tables.size()];
        cached->density = density; cached->distance = distance; cached->table.clear(); cached->bands = 0;
    }
    std::vector<UINT>& table = cached->table;
    UINT& bands = cached->bands;
    const auto count = [&](UINT band, std::uint32_t r) {
        while (band >= bands) {
            for (std::uint32_t k = 0; k < rules.size(); ++k) table.push_back(gc_slot_count(rules[k], density, distance, bands * 4.f));
            ++bands;
        }
        return table[std::size_t(band) * rules.size() + r];
    };
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
        const GcRuleMask& mask = masks[std::size_t(y) * cells_x + x];
        std::uint32_t any = 0;
        for (const std::uint32_t word : mask) any |= word;
        if (!any) continue;
        // Height margins wider than the shader's (liquid surfaces above the ground bounds).
        const float lo[3]{x * kCellSize + origin[0], y * kCellSize + origin[1], low + origin[2] - 32},
                    hi[3]{lo[0] + kCellSize, lo[1] + kCellSize, high + origin[2] + 32};
        bool visible = true;
        for (unsigned k = 0; k < 6 && visible; ++k) {
            const float v[3]{planes[k][0] >= 0 ? hi[0] : lo[0], planes[k][1] >= 0 ? hi[1] : lo[1], planes[k][2] >= 0 ? hi[2] : lo[2]};
            if (planes[k][0] * v[0] + planes[k][1] * v[1] + planes[k][2] * v[2] + planes[k][3] < -1e-3f) visible = false;
        }
        if (!visible) continue;
        const float dx = std::max({lo[0] - eye[0], 0.f, eye[0] - hi[0]}), dy = std::max({lo[1] - eye[1], 0.f, eye[1] - hi[1]});
        const UINT band = UINT(std::sqrt(dx * dx + dy * dy) / 4.f);
        for (unsigned c = 0; c < 6; ++c) {
            UINT clump = 0;
            for (unsigned w = 0; w < kGcRuleWords; ++w) {
                std::uint32_t bits = mask[w] & class_bits[c][w], clumps = bits & clump_bits[w];
                bits &= ~clumps;
                while (bits) {
                    unsigned long r = 0;
                    _BitScanForward(&r, bits);
                    bits &= bits - 1;
                    bounds[c] += count(band, r + w * 32);
                }
                while (clumps) { // Suslanger cells only
                    unsigned long r = 0;
                    _BitScanForward(&r, clumps);
                    clumps &= clumps - 1;
                    clump = std::max(clump, count(band, r + w * 32));
                }
            }
            bounds[c] += clump; // the clump driver rule
        }
    }
    return bounds;
}
} // namespace

// Candidate and survivor buffers for one round (every slot of a round can
// survive), sized before the frame constants carry them. They grow by half
// again over the demand: grown to the exact demand, a pan that
// widens the visible window recreated both (17-46 MB together) nearly every
// frame, and the driver then stalled the frame's next WRITE_DISCARD Map for
// 8-25 ms (zone 3 route: 64 of 66 such stalls within two frames of it).
// The capacity the shaders see was already allowed above a round's demand
// (it never shrinks).
HRESULT Renderer::gc_ensure_stage_buffers(UINT required) {
    if (required <= gc_candidate_capacity_) return S_OK;
    const UINT previous = gc_candidate_capacity_;
    gc_candidates_.Reset(); gc_candidate_uav_.Reset(); gc_survivors_.Reset(); gc_survivor_uav_.Reset();
    gc_candidate_capacity_ = gc_survivor_capacity_ = 0;
    UINT capacity = previous ? std::max(required, previous + previous / 2) : required;
    const auto stage_buffer = [&](UINT stride, ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11UnorderedAccessView>& uav) {
        HRESULT result = make_buffer(device_.Get(), capacity * stride, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            stride, nullptr, buffer);
        D3D11_UNORDERED_ACCESS_VIEW_DESC v{}; v.Format = DXGI_FORMAT_UNKNOWN; v.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; v.Buffer.NumElements = capacity;
        if (SUCCEEDED(result)) result = device_->CreateUnorderedAccessView(buffer.Get(), &v, &uav);
        return result;
    };
    const auto create = [&]() {
        HRESULT result = stage_buffer(kGcCandidateBytes, gc_candidates_, gc_candidate_uav_);
        if (SUCCEEDED(result)) result = stage_buffer(kGcSurvivorBytes, gc_survivors_, gc_survivor_uav_);
        if (FAILED(result)) { gc_candidates_.Reset(); gc_candidate_uav_.Reset(); gc_survivors_.Reset(); gc_survivor_uav_.Reset(); }
        return result;
    };
    HRESULT hr = create();
    if (FAILED(hr) && capacity != required) { capacity = required; hr = create(); } // the headroom did not fit
    if (FAILED(hr)) return hr;
    gc_candidate_capacity_ = gc_survivor_capacity_ = capacity;
    return S_OK;
}

// Cell job lists: per class one entry per window cell (16 bytes).
HRESULT Renderer::gc_ensure_cell_jobs(UINT cells) {
    if (cells <= gc_cell_job_capacity_ && gc_cell_jobs_) return S_OK;
    const UINT capacity = std::max(cells + cells / 4, 1024u), count = capacity * kGcPlaceClasses;
    gc_cell_jobs_.Reset(); gc_cell_job_uav_.Reset(); gc_cell_job_srv_.Reset(); gc_cell_job_capacity_ = 0;
    HRESULT hr = make_buffer(device_.Get(), count * 16, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
        D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16, nullptr, gc_cell_jobs_);
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_UNKNOWN; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; u.Buffer.NumElements = count;
    if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(gc_cell_jobs_.Get(), &u, &gc_cell_job_uav_);
    if (SUCCEEDED(hr)) hr = make_structured_srv(device_.Get(), gc_cell_jobs_.Get(), count, gc_cell_job_srv_);
    if (SUCCEEDED(hr)) gc_cell_job_capacity_ = capacity;
    return hr;
}

// The tuft meshes only the active map places (neighbour passes use their far
// meshes): the neighbour passes never overwrite these pools.
constexpr std::uint64_t kGcKeptByNeighbours = (std::uint64_t(1) << gm_blades) | (std::uint64_t(1) << gm_flower) |
    (std::uint64_t(1) << gm_reed) | (std::uint64_t(1) << gm_cattail) | (std::uint64_t(1) << gm_seagrass) |
    ((~std::uint64_t(0) << gm_first_hosted) & (gm_count >= 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << gm_count) - 1)); // hosted plants
// The far mesh of a near tuft mesh (the coarser close maps cast with it); the mesh itself otherwise.
static unsigned gc_shadow_far_mesh(unsigned mesh) {
    return mesh == gm_blades ? gm_blades_far : mesh == gm_flower ? gm_flower_far : mesh == gm_reed ? gm_reed_far :
        mesh == gm_cattail ? gm_cattail_far : mesh == gm_seagrass ? gm_seagrass_far : mesh;
}
// The near mesh a far tuft mesh casts with; the mesh itself otherwise.
static unsigned gc_shadow_near_mesh(unsigned mesh) {
    return mesh == gm_blades_far ? gm_blades : mesh == gm_flower_far ? gm_flower : mesh == gm_reed_far ? gm_reed :
        mesh == gm_cattail_far ? gm_cattail : mesh == gm_seagrass_far ? gm_seagrass : mesh;
}

HRESULT Renderer::render_ground_cover(const FixedState& frame, const std::array<float,16>& world_to_clip) noexcept {
    // Placements in a row with the same camera and settings (the cover set
    // is then the same: owned_shadow_casters_animate).
    const std::uint64_t revision = debug_overlay_.config().revision();
    gc_still_placements_ = world_to_clip == gc_still_clip_ && revision == gc_still_revision_ ? gc_still_placements_ + 1 : 0;
    gc_still_clip_ = world_to_clip; gc_still_revision_ = revision;
    if(d3d12_)return render_ground_cover_d3d12(frame,world_to_clip);
    const int level = configured_integer(debug_overlay_.config(), "ground_cover", 2);
    if (level <= 0) {
        // Neighbour contact owns a use of these same grids and paint resources.
        if(configured_floating_point(debug_overlay_.config(),"contact_blend",.7f)<=0&&
            (gc_place_cs_||gc_failed_))release_ground_cover();
        return S_OK;
    }
    const auto fail = [&](const char* reason) {
        gc_failed_ = true; OutputDebugStringA(reason); OutputDebugStringA("\n");
        bridge_append_probe_event("ground_cover_omitted", reason);
        return S_OK;
    };
    // A world frame whose cover draws nothing for a missing input: one line
    // once the same reason has held for kSkipReportMs (the shader compile,
    // map entry and atlas loading normally pass sooner). Drawing re-arms it.
    const auto skip = [&](const char* reason) {
        if (gc_skip_frame_ == native_frame_index_) return S_OK;
        gc_skip_frame_ = native_frame_index_;
        const ULONGLONG now = GetTickCount64();
        if (reason != gc_skip_reason_) { gc_skip_reason_ = reason; gc_skip_since_ms_ = now; gc_skip_reported_ = false; }
        constexpr ULONGLONG kSkipReportMs = 10000;
        if (!gc_skip_reported_ && now - gc_skip_since_ms_ >= kSkipReportMs) {
            gc_skip_reported_ = true;
            char detail[192];
            std::snprintf(detail, sizeof(detail), "%s; no cover drawn for %llu s", reason,
                static_cast<unsigned long long>((now - gc_skip_since_ms_) / 1000));
            bridge_append_probe_event("ground_cover_skipped", detail);
        }
        return S_OK;
    };
    try {
    // One draw per world frame (a later call in a drawn frame is not a skip).
    if (gc_failed_ || !device_ || !context_ || gc_drawn_frame_ == native_frame_index_) return S_OK;
    if (!rtv_ || !dsv_) return skip("no world colour/depth target");
    if (scene_composited_) return skip("world already composited before the cover pass");
    const HRESULT pipeline = ensure_ground_cover_pipeline();
    if (FAILED(pipeline)) return fail("EID3D11 ground cover: shaders or pipeline objects unavailable; ground cover omitted.");
    if (pipeline == S_FALSE) return skip("shaders still compiling");
    // Only in a frame whose terrain was drawn.
    if (ambient_terrain_frame_ != native_frame_index_) return skip("no terrain frame published this frame");
    gc_drawn_frame_ = native_frame_index_;
    // The sun shadow pass of the next frame draws this frame's placement only
    // once it completed (the snapshot after the active draws).
    gc_shadow_ready_ = false;
    // The CPU preparation below (scene walks, uploads) is ground cover work;
    // open the scope before it so it is not billed to the preceding pass.
    transition_profile_pass("ground_cover");
    AmbientWorldSource inputs;
    if (!bridge_ambient_world_source(inputs) || !inputs.terrain) return skip("no retained terrain source");
    const WorldEnvironment environment = bridge_world_fog_snapshot().environment;
    if (!environment.valid) return skip("game environment snapshot invalid this frame");
    // The main-menu map is a real outdoor scene: it grows cover like any map
    // (ambient particles and critters keep their own menu exclusion).
    if (!rebuild_ambient_particle_map(inputs, environment) || !ambient_ground_srv_ || !ambient_type_srv_)
        return skip("shared area/height grid unavailable");
    // Cover accepts sand corners and suppresses meadow cover on plain soil/
    // paving families once they load off-thread; per-tile types until then.
    if (gc_sand_generation_ != ambient_map_generation_ && poll_terrain_tile_families()) {
        gc_sand_generation_ = ambient_map_generation_;
        const auto sand = terrain_tile_sand_slots(tile_families_);
        const auto bare = terrain_tile_bare_corners(tile_families_);
        const auto soft = terrain_tile_soft_sand_corners(tile_families_);
        gc_soft_sand_ = std::any_of(soft.begin(), soft.end(), [](std::uint8_t m) { return m != 0; });
        const auto count = std::count(sand.begin(), sand.end(), true);
        ComPtr<ID3D11ShaderResourceView> type;
        if (count || std::any_of(bare.begin(), bare.end(), [](std::uint8_t m) { return m != 0; })) {
            std::vector<std::uint8_t> used;
            const auto lanes = ground_cover_corner_lanes(ground_cover_tiles(*inputs.terrain, ambient_tiles_x_, ambient_tiles_y_, used));
            const auto types = ambient::terrain_cover_types(ambient::terrain_base_slots(*inputs.terrain), lanes, inputs.terrain->tile_types, sand, bare, soft);
            if (types.size() == std::size_t(ambient_tiles_x_) * ambient_tiles_y_ &&
                SUCCEEDED(make_grid_srv(device_.Get(), ambient_tiles_x_, ambient_tiles_y_, DXGI_FORMAT_R16_UINT, types.data(), ambient_tiles_x_ * 2, type)))
                ambient_type_srv_ = type;
        }
        char detail[320]; std::snprintf(detail, sizeof(detail), "%s: %lld sand slots (%s)",
            type ? "terrain type or sand family" : "terrain type only", static_cast<long long>(count), tile_families_.source.c_str());
        bridge_append_probe_event("ground_cover_beach_sand", detail);
    }
    if (FAILED(update_ground_cover_maps(inputs)))
        return fail("EID3D11 ground cover: terrain fields or colour map unavailable; ground cover omitted.");
    // Prepare before publishing the blend field: failed pieces never flavour
    // another map's cover. Only compact rectangles survive on the CPU.
    struct ZonePiece { float bounds[4]; std::uint32_t zone, padding[3]{}; };
    static_assert(sizeof(ZonePiece)==32);
    static thread_local std::vector<ZonePiece> zone_pieces; // scratch, reused every frame
    zone_pieces.clear();
    zone_pieces.push_back({{0,0,float(ambient_tiles_x_)*2,float(ambient_tiles_y_)*2},std::uint32_t(ambient_zone_)});
    for(std::size_t i=0;i<gc_neighbours_.size();) {
        auto& n=gc_neighbours_[i];
        if(!n.prepared && FAILED(prepare_ground_cover_neighbour(n))) {
            char line[192];std::snprintf(line,sizeof(line),"map=%s ground_cover=omitted reason=fields_or_colour_map_unavailable",n.name.c_str());
            bridge_neighbour_diagnostic(line);
            gc_neighbours_.erase(gc_neighbours_.begin()+std::ptrdiff_t(i));
            continue;
        }
        const auto zone=ambient::classify_zone(n.name.c_str(),false,environment.region);
        zone_pieces.push_back({{n.origin[0],n.origin[1],n.origin[0]+float(n.tiles_x)*2,n.origin[1]+float(n.tiles_y)*2},std::uint32_t(zone)});
        ++i;
    }
    // Reallocate only when the piece count changes; upload the current
    // authoritative placement when it differs from the uploaded one. The
    // SRV's dimensions are the exact live count.
    const UINT zone_bytes=UINT(zone_pieces.size()*sizeof(ZonePiece));
    const bool zone_resized=!gc_zone_pieces_||gc_zone_uploaded_.size()!=zone_bytes;
    if(zone_resized) {
        gc_zone_uploaded_.clear();
        gc_zone_srv_.Reset();gc_zone_pieces_.Reset();
        if(FAILED(make_buffer(device_.Get(),zone_bytes,D3D11_BIND_SHADER_RESOURCE,D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            sizeof(ZonePiece),nullptr,gc_zone_pieces_,D3D11_USAGE_DYNAMIC,D3D11_CPU_ACCESS_WRITE)) ||
           FAILED(make_structured_srv(device_.Get(),gc_zone_pieces_.Get(),UINT(zone_pieces.size()),gc_zone_srv_)))
            return fail("EID3D11 ground cover: zone blend buffer unavailable; cover omitted.");
    }
    const auto* zone_data=reinterpret_cast<const std::uint8_t*>(zone_pieces.data());
    if(zone_resized||std::memcmp(gc_zone_uploaded_.data(),zone_data,zone_bytes)!=0) {
        D3D11_MAPPED_SUBRESOURCE zone_mapped{};
        if(FAILED(context_->Map(gc_zone_pieces_.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&zone_mapped)))
            return fail("EID3D11 ground cover: zone blend upload failed; cover omitted.");
        std::memcpy(zone_mapped.pData,zone_data,zone_bytes);context_->Unmap(gc_zone_pieces_.Get(),0);
        gc_zone_uploaded_.assign(zone_data,zone_data+zone_bytes);
    }
    if(FAILED(update_contact_blend_maps()))
        return fail("EID3D11 snow terrain art unavailable; cover omitted.");
    const Quality quality = quality_level(level);
    if (level != gc_level_) { gc_level_ = level; for (auto& pass : gc_capacity_) pass.fill(0); gc_instances_.Reset(); }

    // Camera.
    float inverse[16]{};
    if (!ambient_occlusion_invert(world_to_clip.data(), inverse) || std::abs(inverse[14]) < 1e-12f)
        return skip("world camera not invertible");
    const float eye[3]{inverse[2] / inverse[14], inverse[6] / inverse[14], inverse[10] / inverse[14]};
    // Cover reaches every ground height the camera can show. Sector bounds
    // come from the decoded terrain, including lower ground beyond the eye.
    if (inputs.terrain->sectors.empty()) return skip("terrain has no sectors");
    // The terrain asset is immutable: its height range is scanned once per asset.
    if (gc_height_terrain_.expired() || gc_height_terrain_.owner_before(inputs.terrain) || inputs.terrain.owner_before(gc_height_terrain_)) {
        gc_height_range_[0] = inputs.terrain->sectors.front().bounds.minimum[2];
        gc_height_range_[1] = inputs.terrain->sectors.front().bounds.maximum[2];
        for (const auto& sector : inputs.terrain->sectors) {
            gc_height_range_[0] = std::min(gc_height_range_[0], sector.bounds.minimum[2]);
            gc_height_range_[1] = std::max(gc_height_range_[1], sector.bounds.maximum[2]);
        }
        gc_height_terrain_ = inputs.terrain;
    }
    const float lowest = gc_height_range_[0], highest = gc_height_range_[1];
    const float map_x = float(ambient_tiles_x_) * 2, map_y = float(ambient_tiles_y_) * 2;
    // F10 ground_cover_distance: its own limit, not the draw distance.
    const float cover_limit = float(configured_integer(debug_overlay_.config(), "ground_cover_distance", 200));
    const float reach = std::min(visible_ground_reach(inverse, eye, lowest, highest, map_x, map_y), cover_limit);
    if (!(reach > 0)) return skip("camera shows no ground");
    // Large Suslanger plants (user 2026-11-20): at Ultra on a desert
    // map they reach on past the cover limit to where the camera pass culls
    // terrain and objects (full fog or the draw distance); only the clump
    // driver walks the cells beyond (gcCellSlots), dithering out (gcBuildOf).
    float large_reach = 0;
    if (level >= 3 && gc_cell_masks_desert_ && fog_cull_frame_ + 1 >= native_frame_index_) {
        large_reach = std::min(visible_ground_reach(inverse, eye, lowest, highest, map_x, map_y), terrain_lod_hidden_distance_);
        if (!(large_reach > reach)) large_reach = 0;
    }
    const float window_reach = std::max(reach, large_reach);
    const int cells_x = int(std::ceil(map_x / kCellSize)), cells_y = int(std::ceil(map_y / kCellSize));
    const int x0 = std::max(0, int(std::floor((eye[0] - window_reach) / kCellSize))), y0 = std::max(0, int(std::floor((eye[1] - window_reach) / kCellSize)));
    const int x1 = std::min(cells_x, int(std::ceil((eye[0] + window_reach) / kCellSize))), y1 = std::min(cells_y, int(std::ceil((eye[1] + window_reach) / kCellSize)));
    if (x1 <= x0 || y1 <= y0) return skip("camera window outside the map");

    // Pools: sized from the counts of an earlier frame (non-blocking readback).
    // Every finished readback is read, oldest first; a slot still in flight
    // is never copied into again. The former 3-slot ring re-copied each slot
    // every frame, so with the GPU 3 frames behind (default frame latency)
    // no copy was ever finished when mapped: 479 frames without a count in
    // a zone2 neighbour-corner run, while the pool overflowed and flickered.
    while (gc_readback_pending_) {
        auto& staging = gc_count_readback_[gc_readback_head_];
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) break;
        gc_readback_head_ = (gc_readback_head_ + 1) % UINT(gc_count_readback_.size()); --gc_readback_pending_;
        {
            const auto* counts = static_cast<const std::uint32_t*>(mapped.pData);
            // Grow ahead of demand: at 70% of a pass's region (before the 80%
            // thinning) to one and a half times the demand.
            for (unsigned p = 0; p < gc_count_passes_ && p < gc_capacity_.size(); ++p)
                for (unsigned m = 0; m < gm_count; ++m) {
                    const UINT demand = counts[p * gm_count + m];
                    auto& capacity = gc_capacity_[p][m];
                    if (demand > capacity - capacity * 3 / 10) { capacity = demand + demand / 2 + 64; gc_grow_ = true; }
                }
            context_->Unmap(staging.Get(), 0);
        }
    }
    // Hosted plants: this frame's host records; their meshes' pools hold every host.
    const bool hosted = gc_prepare_hosted();
    if (hosted && gc_hosted_uploaded_ != gc_hosted_frame_.revision) {
        gc_hosted_.Reset(); gc_hosted_srv_.Reset(); gc_hosted_count_ = 0;
        gc_hosted_uploaded_ = gc_hosted_frame_.revision; // tried once a revision, never rebuilt every frame
        HostedUpload up;
        // The records alone when the map's vertex, index and texture buffers
        // hold what they name (HostedKept); else the whole upload.
        const bool built = build_hosted_upload(gc_hosted_frame_, up, gc_hosted_vertex_srv_ && gc_hosted_index_srv_, gc_hosted_art_srv_ != nullptr);
        if (!built || !up.records_only) {
            gc_hosted_vertices_.Reset(); gc_hosted_vertex_srv_.Reset(); gc_hosted_indices_.Reset(); gc_hosted_index_srv_.Reset(); gc_hosted_art_srv_.Reset();
        }
        HRESULT hr = built && !up.records.empty() ? S_OK : E_FAIL;
        if (SUCCEEDED(hr)) hr = make_buffer(device_.Get(), UINT(up.records.size() * sizeof(HostedPlantGpu)), D3D11_BIND_SHADER_RESOURCE,
            D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(HostedPlantGpu), up.records.data(), gc_hosted_, D3D11_USAGE_IMMUTABLE);
        if (SUCCEEDED(hr)) hr = make_structured_srv(device_.Get(), gc_hosted_.Get(), UINT(up.records.size()), gc_hosted_srv_);
        if (SUCCEEDED(hr) && !up.records_only) hr = make_buffer(device_.Get(), UINT(up.vertices.size() * sizeof(GcVertex)), D3D11_BIND_SHADER_RESOURCE,
            D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GcVertex), up.vertices.data(), gc_hosted_vertices_, D3D11_USAGE_IMMUTABLE);
        if (SUCCEEDED(hr) && !up.records_only) hr = make_structured_srv(device_.Get(), gc_hosted_vertices_.Get(), UINT(up.vertices.size()), gc_hosted_vertex_srv_);
        if (SUCCEEDED(hr) && !up.records_only) hr = make_buffer(device_.Get(), UINT(up.indices.size() * 4), D3D11_BIND_SHADER_RESOURCE,
            D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4, up.indices.data(), gc_hosted_indices_, D3D11_USAGE_IMMUTABLE);
        if (SUCCEEDED(hr) && !up.records_only) hr = make_structured_srv(device_.Get(), gc_hosted_indices_.Get(), UINT(up.indices.size()), gc_hosted_index_srv_);
        if (SUCCEEDED(hr) && !up.records_only && !up.textures.empty()) {
            std::vector<std::vector<std::uint8_t>> levels; std::vector<D3D11_SUBRESOURCE_DATA> initial; D3D11_TEXTURE2D_DESC d{};
            hr = stack_hosted_textures(up.textures, levels, d.Width, d.Height, d.MipLevels) ? S_OK : E_FAIL;
            for (const auto& level : levels) initial.push_back({level.data(), std::max(1u, (d.Width >> UINT(initial.size())) / 4) * 8, 0});
            d.ArraySize = 1; d.Format = DXGI_FORMAT_BC1_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> art;
            if (SUCCEEDED(hr)) hr = device_->CreateTexture2D(&d, initial.data(), &art);
            if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(art.Get(), nullptr, &gc_hosted_art_srv_);
        }
        if (FAILED(hr)) return fail("EID3D11 ground cover: hosted plant buffers unavailable; ground cover omitted.");
        gc_hosted_count_ = UINT(up.records.size()); gc_hosted_uploaded_ = gc_hosted_frame_.revision; gc_hosted_upload_frame_ = native_frame_index_; log_hosted_upload(up);
    }
    // One pool region per placement pass: the active map and every neighbour map.
    const UINT placement_passes = UINT(1 + gc_neighbours_.size());
    if (gc_capacity_.size() < placement_passes) { gc_capacity_.resize(placement_passes); gc_base_.resize(placement_passes); }
    if (gc_draw_constants_.size() < placement_passes) gc_draw_constants_.resize(placement_passes);
    // The count buffer (per pass and mesh) and its readbacks follow the passes;
    // counts still in flight in the smaller buffers are dropped.
    if (placement_passes > gc_count_passes_) {
        const UINT bytes = placement_passes * gm_count * 4;
        gc_counts_.Reset(); gc_counts_uav_.Reset(); gc_count_passes_ = 0;
        gc_readback_head_ = gc_readback_pending_ = 0;
        HRESULT hr = make_buffer(device_.Get(), bytes, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, nullptr, gc_counts_);
        if (SUCCEEDED(hr)) hr = make_raw_uav(device_.Get(), gc_counts_.Get(), bytes, gc_counts_uav_);
        for (auto& readback : gc_count_readback_) {
            readback.Reset();
            if (SUCCEEDED(hr)) hr = make_buffer(device_.Get(), bytes, 0, 0, 0, nullptr, readback, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        }
        if (FAILED(hr)) return fail("EID3D11 ground cover: count buffer allocation failed; ground cover omitted.");
        gc_count_passes_ = placement_passes;
    }
    // The sun caster lists' draw arguments, per pass, close map and mesh: map 0
    // draws every tuft with its near mesh, maps 1 and 2 with its far mesh; the
    // counts start at zero each frame.
    if (placement_passes > gc_caster_args_passes_) {
        gc_caster_args_.Reset(); gc_caster_args_uav_.Reset(); gc_caster_args_passes_ = 0;
        gc_caster_args_template_.assign(std::size_t(placement_passes) * 3 * gm_count, {});
        for (std::size_t k = 0; k < gc_caster_args_template_.size(); ++k) {
            const unsigned mesh = unsigned(k % gm_count), map = unsigned(k / gm_count % 3);
            gc_caster_args_template_[k] = gc_args_template_[map == 0 ? gc_shadow_near_mesh(mesh) : gc_shadow_far_mesh(mesh)];
        }
        const UINT bytes = placement_passes * 3 * gm_count * 20;
        HRESULT hr = make_buffer(device_.Get(), bytes, D3D11_BIND_UNORDERED_ACCESS,
            D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, gc_caster_args_template_.data(), gc_caster_args_);
        if (SUCCEEDED(hr)) hr = make_raw_uav(device_.Get(), gc_caster_args_.Get(), bytes, gc_caster_args_uav_);
        if (FAILED(hr)) return fail("EID3D11 ground cover: caster argument allocation failed; ground cover omitted.");
        gc_caster_args_passes_ = placement_passes;
    }
    if (!gc_instances_ || gc_grow_ || placement_passes != gc_pass_count_) {
        if (!gc_instances_) for (const auto& rule : rule_table()) { // first estimate (densest rule); demand corrects it
            const float band = .5f * (rule.lod_near + rule.lod_far) * quality.distance;
            gc_capacity_[0][rule.mesh] = std::max(gc_capacity_[0][rule.mesh], UINT(rule_mean_density(rule) * quality.density * 3.14159f * band * band * .3f) + 64);
        }
        // A neighbour pass without a region yet starts from the active map's (its
        // tufts go to the far meshes, so a far mesh takes its near mesh's share
        // too); its own demand corrects it within a few frames.
        for (unsigned p = 1; p < placement_passes; ++p)
            for (unsigned m = 0; m < gm_count; ++m) {
                if (gc_capacity_[p][m] || (kGcKeptByNeighbours >> m) & 1u) continue;
                const unsigned near_mesh = gc_shadow_near_mesh(m);
                gc_capacity_[p][m] = gc_capacity_[0][m] + (near_mesh != m ? gc_capacity_[0][near_mesh] : 0) + 64;
            }
        UINT total = 0;
        for (unsigned p = 0; p < placement_passes; ++p) {
            UINT pass_total = 0;
            for (unsigned m = 0; m < gm_count; ++m) { gc_base_[p][m] = total + pass_total; pass_total += gc_capacity_[p][m]; }
            // One pass's instances are one per-instance dispatch.
            if (pass_total > kGcStageLimit) return fail("EID3D11 ground cover: instance pools exceed one shadow dispatch; ground cover omitted.");
            total += pass_total;
        }
        gc_pass_count_ = placement_passes;
        // The pool buffers keep a quarter more than the assigned slots. A mesh that
        // outgrows its share re-partitions inside them (only the bases move;
        // every slot is rewritten each frame), so the ~135 MB of pool buffers
        // are not recreated for a few KB of growth: each recreation stalled
        // one Map or Present 10-20 ms (zone 3 route, frames 2158/2275/2301).
        HRESULT hr = S_OK;
        if (!gc_instances_ || total > gc_instance_capacity_) {
            const UINT slots = total + total / 4;
            gc_instance_capacity_ = 0;
            gc_instances_.Reset(); gc_instance_srv_.Reset(); gc_instance_uav_.Reset();
            gc_shade_input_.Reset(); gc_shade_input_uav_.Reset();
            hr = make_buffer(device_.Get(), slots * UINT(sizeof(GcInstanceGpu)), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(GcInstanceGpu), nullptr, gc_instances_);
            D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_UNKNOWN; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; u.Buffer.NumElements = slots;
            if (SUCCEEDED(hr)) hr = make_structured_srv(device_.Get(), gc_instances_.Get(), slots, gc_instance_srv_);
            if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(gc_instances_.Get(), &u, &gc_instance_uav_);
            // Sun shadow inputs per pool slot (gcShadeCS), 16 bytes.
            if (SUCCEEDED(hr)) hr = make_buffer(device_.Get(), slots * 16, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16,
                nullptr, gc_shade_input_);
            if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(gc_shade_input_.Get(), &u, &gc_shade_input_uav_);
            // Per-frame draw inputs per pool slot (gcPrepCS), 32 bytes.
            gc_draw_inputs_.Reset(); gc_draw_input_srv_.Reset(); gc_draw_input_uav_.Reset();
            if (SUCCEEDED(hr)) hr = make_buffer(device_.Get(), slots * 32, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 32, nullptr, gc_draw_inputs_);
            if (SUCCEEDED(hr)) hr = make_structured_srv(device_.Get(), gc_draw_inputs_.Get(), slots, gc_draw_input_srv_);
            if (SUCCEEDED(hr)) hr = device_->CreateUnorderedAccessView(gc_draw_inputs_.Get(), &u, &gc_draw_input_uav_);
            // Sun caster lists (gcCasterListCS), 4 bytes per pool slot and close map;
            // each map's list third has its own view.
            gc_caster_slots_.Reset(); for (auto& view : gc_caster_slot_srv_) view.Reset(); gc_caster_slot_uav_.Reset();
            if (SUCCEEDED(hr)) hr = make_buffer(device_.Get(), slots * 12, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4, nullptr, gc_caster_slots_);
            for (UINT map = 0; map < 3 && SUCCEEDED(hr); ++map) {
                D3D11_SHADER_RESOURCE_VIEW_DESC v{}; v.Format = DXGI_FORMAT_UNKNOWN; v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                v.Buffer.FirstElement = map * slots; v.Buffer.NumElements = slots;
                hr = device_->CreateShaderResourceView(gc_caster_slots_.Get(), &v, &gc_caster_slot_srv_[map]);
            }
            if (SUCCEEDED(hr)) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC lists = u; lists.Buffer.NumElements = slots * 3;
                hr = device_->CreateUnorderedAccessView(gc_caster_slots_.Get(), &lists, &gc_caster_slot_uav_);
            }
            if (SUCCEEDED(hr)) gc_instance_capacity_ = slots;
        }
        // Each pass and mesh's pool base is constant until the pool is partitioned again.
        for (unsigned p = 0; p < placement_passes; ++p)
            for (unsigned mesh = 0; mesh < gm_count && SUCCEEDED(hr); ++mesh) {
                const std::uint32_t values[4]{gc_base_[p][mesh], 0, gc_mesh_first_vertex_[mesh], 0};
                gc_draw_constants_[p][mesh].Reset();
                hr = make_buffer(device_.Get(), 16, D3D11_BIND_CONSTANT_BUFFER, 0, 0, values, gc_draw_constants_[p][mesh], D3D11_USAGE_IMMUTABLE);
            }
        if (FAILED(hr)) return fail("EID3D11 ground cover: instance pool allocation failed; ground cover omitted.");
        gc_grow_ = false;
    }


    // Units near the eye bend the grass: position, reach and strength by body size.
    const float grass_reach = reach + kCellSize;
    {
    const frame_acct::Scope accounted(frame_acct::ours_gc_units);
    bridge_ground_cover_units(eye[0], eye[1], grass_reach, gc_unit_input_, nullptr, &gc_unit_trails_);
    // Game-owned lasting tracks. Read the entire validated list, regardless
    // of unit visibility; the GPU clips stamps to the camera's cover window.
    // Capacity is retained, not allocated anew each frame, and has no cap.
    if (!bridge_ground_cover_footprints(gc_footprint_input_, &gc_snow_prints_)) {
        gc_failed_ = true; // the bridge already logged the exact first failure
        return S_OK;
    }
    // Corpses the game still shows press the same mask while the body lasts.
    bridge_ground_cover_corpses(eye[0], eye[1], reach + kCellSize, gc_footprint_input_);
    }
    // Reuse the authoritative shown, grounded, live-unit snapshot. Hidden,
    // undetected and invisible units were rejected by that bridge (the unit
    // drawing rule) and never stamp here, so cover cannot reveal them.
    for (const auto& unit : gc_unit_input_)
        gc_footprint_input_.push_back(live_unit_splat(unit[0], unit[1], unit[3]));
    if (gc_footprint_input_.size() > UINT_MAX / sizeof(FootprintSplat))
        return fail("EID3D11 ground cover: footprint buffer exceeds D3D11 addressable size; cover omitted.");
    const UINT footprint_count = static_cast<UINT>(gc_footprint_input_.size());

    // Recovery advances in authoritative game seconds: pause freezes it
    // and game speed scales it. Marker targets use the same precise clock.
    const double seconds = environment.world_time * kGroundCoverSecondsPerSegment;
    const float trail_dt = gc_trail_seconds_ >= 0 ? float(std::max(seconds - gc_trail_seconds_, 0.0)) : 0.f;
    gc_trail_seconds_ = seconds;
    const bool trail_was_clear = gc_trail_recovery_ <= 0;
    // No pressing source and a fully recovered state: no upload, pass or read.
    const bool trail_active = footprint_count || !trail_was_clear;
    bool trail_update = false;
    ComPtr<ID3D11ShaderResourceView> trail_previous; // null: the state starts from zero
    int shift_x = 0, shift_y = 0;
    if (trail_active) {
        const std::uint64_t width = std::uint64_t(x1 - x0) * kTrailTexelsPerCell;
        const std::uint64_t height = std::uint64_t(y1 - y0) * kTrailTexelsPerCell;
        if (width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            return fail("EID3D11 ground cover: footprint window exceeds D3D11 texture dimensions; cover omitted.");
        if (!trail_was_clear) {
            // World-anchored: the window origin moves in whole 4 m cells.
            trail_previous = gc_trail_srv_[gc_trail_index_];
            shift_x = (x0 - gc_trail_origin_x_) * int(kTrailTexelsPerCell);
            shift_y = (y0 - gc_trail_origin_y_) * int(kTrailTexelsPerCell);
        }
        const bool grow = width > gc_trail_width_ || height > gc_trail_height_;
        if (grow) {
            // trail_previous keeps the outgrown state alive for this frame's copy.
            gc_trail_width_ = std::max(gc_trail_width_, UINT(width));
            gc_trail_height_ = std::max(gc_trail_height_, UINT(height));
            for (unsigned k = 0; k < 2; ++k) {
                gc_trail_[k].Reset(); gc_trail_rtv_[k].Reset(); gc_trail_srv_[k].Reset();
                if (FAILED(make_texture(device_.Get(), gc_trail_width_, gc_trail_height_, DXGI_FORMAT_R16_UNORM, 1,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, gc_trail_[k])) ||
                    FAILED(device_->CreateRenderTargetView(gc_trail_[k].Get(), nullptr, &gc_trail_rtv_[k])) ||
                    FAILED(device_->CreateShaderResourceView(gc_trail_[k].Get(), nullptr, &gc_trail_srv_[k])))
                    return fail("EID3D11 ground cover: footprint mask allocation failed; cover omitted.");
            }
            gc_trail_sources_.Reset();gc_trail_sources_rtv_.Reset();gc_trail_sources_srv_.Reset();
            if(FAILED(make_texture(device_.Get(),gc_trail_width_,gc_trail_height_,DXGI_FORMAT_R16G16_FLOAT,1,
                    D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,gc_trail_sources_))||
               FAILED(device_->CreateRenderTargetView(gc_trail_sources_.Get(),nullptr,&gc_trail_sources_rtv_))||
               FAILED(device_->CreateShaderResourceView(gc_trail_sources_.Get(),nullptr,&gc_trail_sources_srv_)))
                return fail("EID3D11 ground cover: current marker field allocation failed; cover omitted.");
            gc_trail_index_ = 1; // the update writes [0]
        }
        // With no game time elapsed the law changes nothing: a static window
        // keeps its state without a pass (pause with tracks in view).
        trail_update = trail_was_clear || grow || trail_dt > 0 || shift_x || shift_y;
        gc_trail_recovery_ = footprint_count ? kTrailReleaseSeconds : std::max(0.f, gc_trail_recovery_ - trail_dt);
    }
    if (trail_update && footprint_count) {
        if (footprint_count > gc_footprint_capacity_) {
            gc_footprints_.Reset(); gc_footprint_srv_.Reset();
            if (FAILED(make_buffer(device_.Get(), footprint_count * UINT(sizeof(FootprintSplat)), D3D11_BIND_SHADER_RESOURCE,
                    D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(FootprintSplat), nullptr, gc_footprints_,
                    D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE)) ||
                FAILED(make_structured_srv(device_.Get(), gc_footprints_.Get(), footprint_count, gc_footprint_srv_)))
                return fail("EID3D11 ground cover: footprint buffer allocation failed; cover omitted.");
            gc_footprint_capacity_ = footprint_count;
        }
        D3D11_MAPPED_SUBRESOURCE track_mapped{};
        if (FAILED(context_->Map(gc_footprints_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &track_mapped)))
            return fail("EID3D11 ground cover: footprint upload failed; cover omitted.");
        std::memcpy(track_mapped.pData, gc_footprint_input_.data(), footprint_count * sizeof(FootprintSplat));
        context_->Unmap(gc_footprints_.Get(), 0);
    }

    // Snow trails: this frame's segments, activity tiles and field window
    // (advance_snow_trails, shared with the D3D12 backend).
    const SnowTrailFrame snow_frame = advance_snow_trails(seconds, eye, inverse, lowest, highest);
    const bool snow_update = snow_frame.update;
    const auto& snow_origin = snow_frame.origin; const auto& snow_tiles = snow_frame.tiles;
    const float snow_centre[2]{snow_frame.centre[0], snow_frame.centre[1]};
    if (snow_update && !gc_snow_[0]) {
        for (unsigned k = 0; k < 2; ++k)
            if (FAILED(make_texture(device_.Get(), snow_trails::kSide, snow_trails::kSide, DXGI_FORMAT_R16G16_FLOAT, 1,
                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, gc_snow_[k])) ||
                FAILED(device_->CreateRenderTargetView(gc_snow_[k].Get(), nullptr, &gc_snow_rtv_[k])) ||
                FAILED(device_->CreateShaderResourceView(gc_snow_[k].Get(), nullptr, &gc_snow_srv_[k])))
                return fail("EID3D11 ground cover: snow trail field allocation failed; cover omitted.");
    }
    const UINT snow_count = UINT(gc_snow_segment_input_.size());
    if (snow_update && snow_count > gc_snow_segment_capacity_) {
        gc_snow_segments_.Reset(); gc_snow_segment_srv_.Reset();
        const UINT capacity = snow_count + snow_count / 2 + 16;
        if (FAILED(make_buffer(device_.Get(), capacity * UINT(sizeof(snow_trails::Segment)), D3D11_BIND_SHADER_RESOURCE,
                D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(snow_trails::Segment), nullptr, gc_snow_segments_,
                D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE)) ||
            FAILED(make_structured_srv(device_.Get(), gc_snow_segments_.Get(), capacity, gc_snow_segment_srv_)))
            return fail("EID3D11 ground cover: snow trail segment buffer allocation failed; cover omitted.");
        gc_snow_segment_capacity_ = capacity;
    }
    if (snow_update && snow_count) {
        D3D11_MAPPED_SUBRESOURCE segments{};
        if (FAILED(context_->Map(gc_snow_segments_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &segments)))
            return fail("EID3D11 ground cover: snow trail segment upload failed; cover omitted.");
        std::memcpy(segments.pData, gc_snow_segment_input_.data(), snow_count * sizeof(snow_trails::Segment));
        context_->Unmap(gc_snow_segments_.Get(), 0);
    }

    // Frame constants.
    GroundCoverConstants c{};
    // The field this frame's cover reads (the updated one, else none), its
    // update step and the snow build-up cover.
    std::memcpy(c.snow_window, snow_frame.window, sizeof(c.snow_window)); std::memcpy(c.snow_step, snow_frame.step, sizeof(c.snow_step));
    // The soft shelter map keeps grass under roofs and crowns green (t70);
    // the prep pass reads it too (the tufts' rain wetness).
    ID3D11ShaderResourceView* shelter_map = nullptr;
    {
        // Rain too: the tufts' wetness (gcPrepCS) stays off under cover.
        const bool shelter = native_rain_valid_ && native_rain_srv_ && (snow_cover_ > 0.f || wet_level_ > 0.f);
        if (shelter) gc_shelter_rows(c.shelter);
        shelter_map = !shelter ? nullptr : native_shelter_soft_valid_ ? native_shelter_soft_srv_[0].Get() : native_rain_srv_.Get();
        context_->PSSetShaderResources(70, 1, &shelter_map);
    }
    std::memcpy(c.snow_tiles, snow_tiles.data(), sizeof(c.snow_tiles)); std::memcpy(c.snow_write, snow_frame.write.data(), sizeof(c.snow_write));
    c.snow_materials[0]=std::uint32_t(contact_maps_.ready);
    c.snow_materials[1]=std::uint32_t(contact_maps_.ready>>32);
    c.snow_materials[2]=terrain2_table_entry(0);
    std::memcpy(c.clip, world_to_clip.data(), sizeof(c.clip));
    jitter_clip(c.clip);
    const auto& m = world_to_clip;
    const auto plane = [&](unsigned index, float sign, unsigned row) {
        float v[4];
        for (unsigned k = 0; k < 4; ++k) v[k] = row == 2 && sign == 0 ? m[8 + k] : m[12 + k] + sign * m[row * 4 + k];
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (unsigned k = 0; k < 4; ++k) c.planes[index][k] = l > 1e-12f ? v[k] / l : v[k];
    };
    plane(0, 1, 0); plane(1, -1, 0); plane(2, 1, 1); plane(3, -1, 1); plane(4, 0, 2); plane(5, -1, 2);
    c.eye[0] = eye[0]; c.eye[1] = eye[1]; c.eye[2] = eye[2]; c.eye[3] = float(std::fmod(seconds, 16384.0));
    c.window[0] = float(x0); c.window[1] = float(y0); c.window[2] = float(x1 - x0); c.window[3] = kCellSize;
    c.grid[0] = float(ambient_tiles_x_); c.grid[1] = float(ambient_tiles_y_);c.grid[2]=float(gm_count);c.grid[3]=float(height_);
    c.quality[0] = quality.distance; c.quality[1] = quality.density; c.quality[2] = configured_terrain_blend(debug_overlay_.config()) ? 1.f : 0.f; c.quality[3] = float(ambient_zone_);
    // Far LOD screen-size thinning (gcFarThin) is off: the far LOD keeps its
    // far_keep density, survivors grown at most grow_max (as before #230).
    c.far_thin[0] = 0.f; c.far_thin[1] = .25f; c.far_thin[2] = large_reach;
    {   // The caster mesh mask of the ground_cover_shadows level (gcCasterListCS).
        const std::uint64_t casters = gc_shadow_caster_mask(configured_integer(debug_overlay_.config(), "ground_cover_shadows", 1));
        c.pass[1] = std::uint32_t(casters); c.pass[2] = std::uint32_t(casters >> 32);
        c.pass[3] = gc_instance_capacity_; // each close map's list third starts at map * pool slots
    }
    // The shared renderer wind (weather_wind.h): direction, spells, storms, gusts.
    const WeatherWindGpu& shared_wind = weather_wind();
    const bool sheltered = ambient::cave_zone(int(ambient_zone_));
    c.wind[0] = shared_wind.direction[0]; c.wind[1] = shared_wind.direction[1];
    // shared_wind.force is the map's force raised to the wind floor.
    const SwayDrive sway = sway_drive(shared_wind.force, shared_wind.speed, sheltered);
    c.wind[2] = sway.amplitude;
    c.wind[3] = sway.travel;
    c.wind2[0] = shared_wind.gust; c.wind2[1] = shared_wind.pulse; c.wind2[2] = terrain_full_sun_ ? 1.f : 0.f;
    c.wind2[3] = c.eye[3]; // no cover motion on D3D11
    // gcCoverClip's crossfade dither walks the upscaler jitter per frame (as nativeLodDiscard).
    c.switches[0] = temporal_upscaler() ? dlss_jitter_[0] + .5f : 0.f;
    c.switches[1] = frame.render[D3DRENDERSTATE_FOGENABLE] != 0 ? 1.f : 0.f;
    c.switches[2] = desert_clump_presence(ambient_map_name_); // the clump bake's presence scale
    // Art present: bark (tree02), stone, then the plant atlases (gcPlantArtMissing).
    std::uint32_t art = (gc_bark_srv_ ? 1u : 0u) | (gc_stone_srv_ ? 2u : 0u);
    for (unsigned k = 0; k < gc_plant_srv_.size(); ++k) if (gc_plant_srv_[k]) art |= 4u << k;
    c.switches[3] = float(art);
    // Zone pieces and the per-cell rule masks of the active map (from its
    // tiles: generation counters only, never addresses) bound the stage
    // buffers exactly.
    static thread_local std::vector<std::array<float, 5>> zones; // scratch, reused every frame
    zones.clear();
    std::uint64_t zones_key = 0;
    for (const auto& piece : zone_pieces) {
        zones.push_back({piece.bounds[0], piece.bounds[1], piece.bounds[2], piece.bounds[3], float(piece.zone)});
        for (unsigned k = 0; k < 4; ++k) { std::uint32_t bits; std::memcpy(&bits, &piece.bounds[k], 4); zones_key = gc_hash(zones_key, bits); }
        zones_key = gc_hash(zones_key, piece.zone);
    }
    {
        // Terrain 2.0 adds the classes its field reaches per tile (bits 24-31).
        const bool t2_tiles = c.quality[2] > 0 && gc_t2_tile_classes_.size() == std::size_t(ambient_tiles_x_) * ambient_tiles_y_;
        const std::uint64_t tiles_key = gc_hash(gc_hash(gc_hash(ambient_map_generation_, ambient_liquid_level_updates_), gc_tree_epoch_),
                                                t2_tiles ? gc_t2_rows_generation_ + 1 : 0);
        if (tiles_key != gc_tile_classes_key_) {
            const auto base = ambient::terrain_base_types(ambient::terrain_base_slots(*inputs.terrain), inputs.terrain->tile_types, {});
            const std::size_t count = std::size_t(ambient_tiles_x_) * ambient_tiles_y_;
            gc_tile_classes_.assign(count, 0xffffu);
            for (std::size_t t = 0; t < count; ++t) {
                const std::uint32_t area = t < ambient_area_.size() ? ambient_area_[t] : 255u, type = t < base.size() ? base[t] : 255u;
                const std::uint32_t trees = t < gc_tree_mask_.size() ? gc_tree_mask_[t] : 0u;
                gc_tile_classes_[t] = area | (type << 8) | (trees << 16) | (t2_tiles ? std::uint32_t(gc_t2_tile_classes_[t]) << 24 : 0u);
            }
            gc_tile_classes_key_ = tiles_key;
        }
        const std::uint64_t key = gc_hash(tiles_key, zones_key);
        if (key != gc_cell_masks_key_) {
            const float origin[3]{};
            gc_cell_masks_ = gc_cell_rule_masks(gc_tile_classes_, ambient_tiles_x_, ambient_tiles_y_, zones, origin);
            gc_cell_masks_desert_ = gc_masks_hold_desert(gc_cell_masks_);
            gc_cell_mask_srv_.Reset();
            if (FAILED(make_grid_srv(device_.Get(), (ambient_tiles_x_ + 1) / 2, (ambient_tiles_y_ + 1) / 2, kGcRuleMaskFormat,
                    gc_cell_masks_.data(), UINT((ambient_tiles_x_ + 1) / 2 * sizeof(GcRuleMask)), gc_cell_mask_srv_)))
                return fail("EID3D11 ground cover: cell rule masks unavailable; ground cover omitted.");
            gc_cell_masks_key_ = key;
        }
    }
    const auto& fog = ambient_terrain_state_;
    c.fog_range[0] = fog.fog_min[0]; c.fog_range[1] = fog.fog_min[1]; c.fog_range[2] = fog.fog_max[0]; c.fog_range[3] = fog.fog_max[1];
    c.fog_control[0] = fog.fog_distance; c.fog_control[1] = fog.fog_enabled ? 1.f : 0.f;
    // Hosted plants end where the camera pass culls their hosts: the nearer of
    // the draw distance and full fog (fogStock.w of this or the last frame).
    hosted_plant_constants(c.fog_control);
    neighbour_fog_constants(neighbour_fog_, c.fog_seam, c.fog_curve, c.fog_span_lo, c.fog_span_hi);
    neighbour_fog_piece_constants(neighbour_fog_, c.fog_piece_info, c.fog_pieces);
    c.fog_color[0] = ((ambient_fog_color_ >> 16) & 255) / 255.f; c.fog_color[1] = ((ambient_fog_color_ >> 8) & 255) / 255.f;
    c.fog_color[2] = (ambient_fog_color_ & 255) / 255.f;
    // tree02 bark tile and end-grain rings; stone02 rock area (prototype crops, pixels / size).
    const float bark[4]{412 / 512.f, 370 / 512.f, 88 / 512.f, 134 / 512.f}, end[4]{435 / 512.f, 8 / 512.f, 65 / 512.f, 67 / 512.f},
                stone[4]{0, 64 / 256.f, 200 / 256.f, 192 / 256.f};
    std::memcpy(c.bark_rect, bark, sizeof(bark)); std::memcpy(c.end_rect, end, sizeof(end)); std::memcpy(c.stone_rect, stone, sizeof(stone));
    for (unsigned k = 0; k < gm_count; ++k) { c.capacity[k] = gc_capacity_[0][k]; c.base[k] = gc_base_[0][k]; }
    c.view[0] = reach;
    // The trail texture spans its whole capacity at fixed world texels from
    // the window origin, so a scroll is an exact whole-texel shift.
    constexpr float trail_texel = kCellSize / float(kTrailTexelsPerCell);
    c.trail_window[0] = float(x0) * kCellSize; c.trail_window[1] = float(y0) * kCellSize;
    c.trail_window[2] = gc_trail_width_ ? 1.f / (float(gc_trail_width_) * trail_texel) : 0;
    c.trail_window[3] = gc_trail_height_ ? 1.f / (float(gc_trail_height_) * trail_texel) : 0;
    c.view[1] = c.view[2] = trail_texel;
    c.view[3] = trail_active ? 1.f : 0.f;
    c.trail_step[0] = float(shift_x); c.trail_step[1] = float(shift_y);
    c.trail_step[2] = trail_dt / kTrailPressSeconds; c.trail_step[3] = trail_dt / kTrailReleaseSeconds;
    // Rebuild from current posed scene boxes: moved/removed objects leave no
    // stale footprint, and no legacy draw stream is consumed or cached.
    bool objects_read;
    {const frame_acct::Scope accounted(frame_acct::ours_gc_objects);
     objects_read=bridge_ground_cover_objects(eye[0],eye[1],reach+kCellSize,gc_object_input_);}
    if(!objects_read)
        return fail("EID3D11 ground cover: static scene bounds unavailable; cover omitted.");
    const std::uint64_t ow=std::uint64_t(x1-x0)*kTrailTexelsPerCell,oh=std::uint64_t(y1-y0)*kTrailTexelsPerCell;
    if(ow>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION||oh>D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION||
       gc_object_input_.size()>UINT_MAX/sizeof(FootprintSplat))
        return fail("EID3D11 ground cover: object mask exceeds D3D11 dimensions; cover omitted.");
    if(!gc_object_mask_||ow>gc_object_width_||oh>gc_object_height_) {
        gc_object_width_=std::max(gc_object_width_,UINT(ow));gc_object_height_=std::max(gc_object_height_,UINT(oh));
        if(FAILED(make_texture(device_.Get(),gc_object_width_,gc_object_height_,DXGI_FORMAT_R8_UNORM,1,
            D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET,0,gc_object_mask_))||
           FAILED(device_->CreateRenderTargetView(gc_object_mask_.Get(),nullptr,&gc_object_rtv_))||
           FAILED(device_->CreateShaderResourceView(gc_object_mask_.Get(),nullptr,&gc_object_srv_)))
            return fail("EID3D11 ground cover: object mask allocation failed; cover omitted.");
        gc_object_mask_current_=false;
    }
    const UINT object_count=UINT(gc_object_input_.size());
    // The mask is window-relative: the same footprints at the same origin in
    // the same texture leave it unchanged (a still or panning-within-a-cell
    // camera over static objects). Anything else redraws it.
    const bool object_mask_update=!object_mask_current(gc_object_mask_current_,gc_object_origin_x_,gc_object_origin_y_,
        gc_object_drawn_,x0,y0,gc_object_input_);
    if(object_mask_update&&object_count>gc_object_capacity_) {
        // Half again over the demand, as the stage buffers (a pan grew it
        // a little nearly every frame); the draw uses object_count.
        const UINT capacity=std::max(object_count,gc_object_capacity_+gc_object_capacity_/2);
        gc_objects_.Reset();gc_object_input_srv_.Reset();gc_object_capacity_=0;
        if(FAILED(make_buffer(device_.Get(),capacity*UINT(sizeof(FootprintSplat)),D3D11_BIND_SHADER_RESOURCE,
            D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,sizeof(FootprintSplat),nullptr,gc_objects_,D3D11_USAGE_DYNAMIC,D3D11_CPU_ACCESS_WRITE))||
           FAILED(make_structured_srv(device_.Get(),gc_objects_.Get(),capacity,gc_object_input_srv_)))
            return fail("EID3D11 ground cover: object buffer unavailable; cover omitted.");
        gc_object_capacity_=capacity;
    }
    if(object_mask_update&&object_count) {
        D3D11_MAPPED_SUBRESOURCE objects{};
        if(FAILED(context_->Map(gc_objects_.Get(),0,D3D11_MAP_WRITE_DISCARD,0,&objects)))
            return fail("EID3D11 ground cover: object upload failed; cover omitted.");
        std::memcpy(objects.pData,gc_object_input_.data(),object_count*sizeof(FootprintSplat));context_->Unmap(gc_objects_.Get(),0);
    }
    c.object_window[0]=float(x0)*kCellSize;c.object_window[1]=float(y0)*kCellSize;
    c.object_window[2]=1.f/(gc_object_width_*trail_texel);c.object_window[3]=1.f/(gc_object_height_*trail_texel);
    // This frame's candidate bound per class (its visible-box cells, each
    // rule's slots at the cell's distance rounded down): rounds of a capacity
    // that holds the largest class in at most 60 rounds, the stage buffers
    // sized to it before the constants carry it. Nothing can overflow.
    const UINT max_cell = gc_cell_slot_bound(quality.density);
    std::array<UINT, kPlaceClassCount> class_rounds{};
    UINT round_capacity = 0;
    {
        const float origin[3]{};
        const auto bounds = gc_window_bounds(gc_cell_masks_, UINT((ambient_tiles_x_ + 1) / 2), eye, x0, y0, x1, y1, lowest, highest, c.planes, origin,
            quality.density, quality.distance, gc_class_rules_);
        UINT most = 0;
        for (const UINT bound : bounds) most = std::max(most, bound);
        // At most about eight rounds per class: each round is three dispatches.
        round_capacity = std::max(kGcRoundSlots, most / 8 + max_cell + 1);
        for (unsigned k = 0; k < kPlaceClassCount; ++k) class_rounds[k] = bounds[k] ? bounds[k] / (round_capacity - max_cell) + 1 : 0;
        if (FAILED(gc_ensure_stage_buffers(round_capacity)) || FAILED(gc_ensure_cell_jobs(UINT((x1 - x0) * (y1 - y0)))))
            return fail("EID3D11 ground cover: placement buffer allocation failed; ground cover omitted.");
    }
    c.stage[0] = gc_candidate_capacity_; c.stage[1] = gc_survivor_capacity_; c.stage[2] = gc_cell_job_capacity_; c.stage[3] = UINT(y1 - y0);
    c.round[0] = gc_candidate_capacity_ - max_cell;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(gc_frame_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        gc_trail_recovery_ = 0; // the state was not advanced: never read it again
        return S_OK;
    }
    std::memcpy(mapped.pData, &c, sizeof(c)); context_->Unmap(gc_frame_constants_.Get(), 0);

    if(object_mask_update) {
    const float clear_mask[4]{};
    context_->ClearRenderTargetView(gc_object_rtv_.Get(),clear_mask);
    if(object_count) {
        context_->OMSetRenderTargets(1,gc_object_rtv_.GetAddressOf(),nullptr);
        D3D11_VIEWPORT mask_viewport{0,0,float(gc_object_width_),float(gc_object_height_),0,1};
        context_->RSSetViewports(1,&mask_viewport);context_->RSSetState(gc_raster_.Get());
        context_->OMSetDepthStencilState(gc_trail_depth_.Get(),0);
        const float factor[4]{1,1,1,1};context_->OMSetBlendState(gc_trail_blend_.Get(),factor,~0u);
        context_->IASetInputLayout(nullptr);context_->IASetIndexBuffer(nullptr,DXGI_FORMAT_UNKNOWN,0);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);context_->GSSetShader(nullptr,nullptr,0);
        context_->VSSetShader(gc_object_vs_.Get(),nullptr,0);context_->PSSetShader(gc_object_ps_.Get(),nullptr,0);
        context_->VSSetConstantBuffers(11,1,gc_frame_constants_.GetAddressOf());context_->PSSetConstantBuffers(11,1,gc_frame_constants_.GetAddressOf());
        context_->VSSetShaderResources(45,1,gc_object_input_srv_.GetAddressOf());context_->DrawInstanced(6,object_count,0,0);
        ID3D11ShaderResourceView* empty=nullptr;context_->VSSetShaderResources(45,1,&empty);
        context_->OMSetRenderTargets(1,rtv_.GetAddressOf(),dsv_.Get());profiler_.add_draw(1,1);profiler_.add_batch(1);
    }
    gc_object_drawn_=gc_object_input_;gc_object_origin_x_=x0;gc_object_origin_y_=y0;gc_object_mask_current_=true;
    }
    // MAX-compose current sources and marker coverage, then recover the old
    // field outside markers. Within a marker, its current fading target
    // replaces history; a stronger current live body still wins the MAX.
    if (trail_update) {
        const UINT target = gc_trail_index_ ^ 1u;
        context_->OMSetRenderTargets(1,gc_trail_sources_rtv_.GetAddressOf(),nullptr);
        const float clear_sources[4]{};context_->ClearRenderTargetView(gc_trail_sources_rtv_.Get(),clear_sources);
        D3D11_VIEWPORT trail_viewport{0, 0, float(gc_trail_width_), float(gc_trail_height_), 0, 1};
        context_->RSSetViewports(1, &trail_viewport); context_->RSSetState(gc_raster_.Get());
        context_->OMSetDepthStencilState(gc_trail_depth_.Get(), 0);
        const float factor[4]{1, 1, 1, 1}; context_->OMSetBlendState(gc_blend_.Get(), factor, ~0u);
        context_->IASetInputLayout(nullptr); context_->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->VSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
        context_->PSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
        context_->PSSetShaderResources(46, 1, trail_previous.GetAddressOf());
        UINT trail_draws = 1;
        if (footprint_count) {
            context_->OMSetBlendState(gc_trail_blend_.Get(), factor, ~0u);
            context_->VSSetShader(gc_trail_vs_.Get(), nullptr, 0); context_->PSSetShader(gc_trail_ps_.Get(), nullptr, 0);
            context_->VSSetShaderResources(45, 1, gc_footprint_srv_.GetAddressOf());
            context_->DrawInstanced(6, footprint_count, 0, 0);
            ID3D11ShaderResourceView* no_footprints = nullptr;
            context_->VSSetShaderResources(45, 1, &no_footprints);
            ++trail_draws;
        }
        context_->OMSetRenderTargets(1,gc_trail_rtv_[target].GetAddressOf(),nullptr);
        context_->OMSetBlendState(gc_blend_.Get(),factor,~0u);
        context_->PSSetShaderResources(49,1,gc_trail_sources_srv_.GetAddressOf());
        context_->VSSetShader(gc_trail_full_vs_.Get(),nullptr,0);context_->PSSetShader(gc_trail_decay_ps_.Get(),nullptr,0);
        context_->Draw(3,0);
        ID3D11ShaderResourceView* no_sources=nullptr;context_->PSSetShaderResources(49,1,&no_sources);
        ID3D11ShaderResourceView* no_previous = nullptr;
        context_->PSSetShaderResources(46, 1, &no_previous);
        context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
        gc_trail_index_ = target; gc_trail_origin_x_ = x0; gc_trail_origin_y_ = y0;
        profiler_.add_draw(trail_draws, trail_draws); profiler_.add_batch(trail_draws);
    }
    // Snow trails: the previous field moved and filled in, then this frame's
    // steps MAX-composed over it, into the other ping-pong texture.
    if (snow_update) {
        const UINT target = gc_snow_index_ ^ 1u;
        ID3D11ShaderResourceView* previous = gc_snow_valid_ ? gc_snow_srv_[gc_snow_index_].Get() : nullptr;
        context_->OMSetRenderTargets(1, gc_snow_rtv_[target].GetAddressOf(), nullptr);
        D3D11_VIEWPORT snow_viewport{0, 0, float(snow_trails::kSide), float(snow_trails::kSide), 0, 1};
        context_->RSSetViewports(1, &snow_viewport); context_->RSSetState(gc_raster_.Get());
        context_->OMSetDepthStencilState(gc_trail_depth_.Get(), 0);
        const float factor[4]{1, 1, 1, 1}; context_->OMSetBlendState(gc_blend_.Get(), factor, ~0u);
        context_->IASetInputLayout(nullptr); context_->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); context_->GSSetShader(nullptr, nullptr, 0);
        context_->VSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
        context_->PSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
        context_->PSSetShaderResources(53, 1, &previous);
        context_->VSSetShader(gc_snow_tile_vs_.Get(), nullptr, 0); context_->PSSetShader(gc_snow_recover_ps_.Get(), nullptr, 0);
        context_->DrawInstanced(6, snow_trails::kTiles * snow_trails::kTiles, 0, 0);
        ID3D11ShaderResourceView* none = nullptr; context_->PSSetShaderResources(53, 1, &none);
        UINT snow_draws = 1;
        if (snow_count) {
            context_->OMSetBlendState(gc_trail_blend_.Get(), factor, ~0u);
            context_->VSSetShader(gc_snow_stamp_vs_.Get(), nullptr, 0); context_->PSSetShader(gc_snow_stamp_ps_.Get(), nullptr, 0);
            context_->VSSetShaderResources(52, 1, gc_snow_segment_srv_.GetAddressOf());
            context_->PSSetShaderResources(43, 1, ambient_type_srv_.GetAddressOf());
            context_->DrawInstanced(6, snow_count, 0, 0);
            context_->VSSetShaderResources(52, 1, &none); context_->PSSetShaderResources(43, 1, &none);
            ++snow_draws;
        }
        context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
        gc_snow_index_ = target; gc_snow_origin_ = snow_origin; gc_snow_active_ = snow_tiles; gc_snow_centre_ = {snow_centre[0], snow_centre[1]};
        gc_snow_valid_ = true;
        if (gc_snow_full_writes_) --gc_snow_full_writes_;
        profiler_.add_draw(snow_draws, snow_draws); profiler_.add_batch(snow_draws);
    }
    ID3D11ShaderResourceView* const snow_srv = snow_update ? gc_snow_srv_[gc_snow_index_].Get() : nullptr;
    ID3D11ShaderResourceView* const trail_srv = trail_active ? gc_trail_srv_[gc_trail_index_].Get() : nullptr;

    // Overflow state, one slot per placement pass (sized by the passes this
    // frame can run); a new buffer starts at zero (full keep, no demand).
    if (gc_overflow_passes_ < 1 + gc_neighbours_.size()) {
        const UINT passes = UINT(1 + gc_neighbours_.size()), bytes = passes * gm_count * 8;
        gc_overflow_uav_.Reset(); gc_overflow_.Reset(); gc_overflow_passes_ = 0;
        if (FAILED(make_buffer(device_.Get(), bytes, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0,
                nullptr, gc_overflow_)) || FAILED(make_raw_uav(device_.Get(), gc_overflow_.Get(), bytes, gc_overflow_uav_)))
            return fail("EID3D11 ground cover: overflow state allocation failed; ground cover omitted.");
        const UINT zero[4]{};
        context_->ClearUnorderedAccessViewUint(gc_overflow_uav_.Get(), zero);
        gc_overflow_passes_ = passes;
    }

    // Placement.
    context_->UpdateSubresource(gc_args_.Get(), 0, nullptr, gc_args_template_.data(), 0, 0);
    if (gc_caster_args_) context_->UpdateSubresource(gc_caster_args_.Get(), 0, nullptr, gc_caster_args_template_.data(), 0, 0);
    const UINT zero_counts[4]{};
    context_->ClearUnorderedAccessViewUint(gc_counts_uav_.Get(), zero_counts);
    ID3D11ShaderResourceView* place_srvs[18]{nullptr, nullptr, ambient_area_srv_.Get(), ambient_height_srv_.Get(), ambient_ground_srv_.Get(),
                                            gc_fields_srv_.Get(), ground_cover_color_srv(), gc_rule_srv_.Get(), nullptr,
                                            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, ambient_type_srv_.Get(), trail_srv};
    context_->CSSetShaderResources(27, 18, place_srvs);
    context_->CSSetShaderResources(47, 1, gc_trees_srv_.GetAddressOf());
    context_->CSSetShaderResources(48, 1, gc_object_srv_.GetAddressOf());
    context_->CSSetShaderResources(50, 1, gc_zone_srv_.GetAddressOf());
    context_->CSSetShaderResources(62, 1, gc_t2_classes_srv_.GetAddressOf()); // the 2.0 class shares (gcQuality.z)
    context_->CSSetShaderResources(51, 1, &snow_srv);
    // This frame's sun cascades for the per-instance blocker search (gcSunGap).
    // Placement binds every compute slot it reads. Afterwards it unbinds the
    // borrowed b2, b6, b12, b13 and s10 (the stages unbind u0-u7 and
    // t54-t61 themselves); every later compute pass binds its own inputs.
    const auto unbind_cs_placement = [&] {
        ID3D11Buffer* no_buffer = nullptr; ID3D11SamplerState* no_sampler = nullptr;
        context_->CSSetConstantBuffers(2, 1, &no_buffer);
        context_->CSSetConstantBuffers(6, 1, &no_buffer);
        context_->CSSetConstantBuffers(12, 1, &no_buffer);
        context_->CSSetConstantBuffers(13, 1, &no_buffer);
        context_->CSSetSamplers(10, 1, &no_sampler);
    };
    context_->CSSetConstantBuffers(2, 1, native_shadow_constants_.GetAddressOf());
    context_->CSSetShaderResources(9, 1, native_shadow_depth_srv_.GetAddressOf());
    // Per-tuft soft visibility: the plane-compare gather sampler and the
    // history's per-frame disk jitter (gcSunVisibility).
    context_->CSSetSamplers(10, 1, native_shadow_gather_sampler_.GetAddressOf());
    context_->CSSetConstantBuffers(6, 1, shadow_history_constants_.GetAddressOf());
    context_->CSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
    context_->CSSetSamplers(8, 1, gc_clamp_.GetAddressOf());
    ID3D11UnorderedAccessView* uavs[5]{gc_instance_uav_.Get(), gc_args_uav_.Get(), gc_counts_uav_.Get(), nullptr, gc_overflow_uav_.Get()};
    ID3D11UnorderedAccessView* no_uavs[8]{};
    // Settings permutations of this frame: the sun shadow state as the shadow
    // constants carry it (enabled maps, far maps, softness), trails, fog and
    // cloud shadow; every program variant compiles the off state out.
    bool sun_maps = false;
    for (UINT index = 0; index < 5; ++index)
        sun_maps |= native_shadows_enabled_ && native_shadow_frame_.slices[index].enabled && native_shadow_valid_[index];
    const bool sun_far = native_shadow_frame_.slices[4].bias[2] > .5f, sun_on = sun_maps || sun_far;
    const bool sun_soft = native_shadow_softness_[2] > .5f;
    const unsigned sun_state = gc_sun_state(sun_on, sun_soft, sun_far);
    const bool snow_trails = c.snow_window[3] > 0 && snow_srv != nullptr;
    const bool active_trails = c.view[3] != 0 || snow_trails;
    // Stage counters of every class and round: (0 groups, 1, 1, 0 count).
    static const std::vector<UINT> stage_reset = [] {
        std::vector<UINT> values(kPlaceClassCount * kGcMaxRounds * 4, 0);
        for (std::size_t k = 0; k < values.size(); k += 4) values[k + 1] = values[k + 2] = 1;
        return values;
    }();
    ID3D11ShaderResourceView* no_stage[8]{};
    // Habitat and build of one class (or all rules) after its stage 1, each
    // stage's count feeding the next stage's indirect dispatch.
    const auto stages_23 = [&](UINT offset, ID3D11ComputeShader* habitat, ID3D11ComputeShader* build) {
        ID3D11UnorderedAccessView* habitat_out[5]{gc_stage_count_uav_[1].Get(), uavs[4], nullptr, gc_candidate_uav_.Get(), gc_survivor_uav_.Get()};
        context_->CSSetUnorderedAccessViews(3, 5, habitat_out, nullptr);
        context_->CSSetShaderResources(54, 1, gc_stage_count_srv_[0].GetAddressOf());
        context_->CSSetShader(habitat, nullptr, 0);
        context_->DispatchIndirect(gc_stage_counts_[0].Get(), offset);
        ID3D11UnorderedAccessView* build_out[5]{nullptr, uavs[4], gc_shade_input_uav_.Get(), gc_survivor_uav_.Get(), nullptr};
        context_->CSSetUnorderedAccessViews(3, 5, build_out, nullptr);
        context_->CSSetShaderResources(54, 1, gc_stage_count_srv_[1].GetAddressOf());
        context_->CSSetShader(build, nullptr, 0);
        context_->DispatchIndirect(gc_stage_counts_[1].Get(), offset);
        context_->CSSetShaderResources(54, 1, no_stage);
    };
    // The pool finalize and the per-instance sun shadow of a pass.
    const auto finish_pass = [&]() {
        ID3D11UnorderedAccessView* work_out[5]{gc_work_uav_.Get(), uavs[4], gc_shade_input_uav_.Get(), nullptr, nullptr};
        context_->CSSetUnorderedAccessViews(3, 5, work_out, nullptr);
        context_->CSSetShader(gc_finalize_cs_.Get(), nullptr, 0);
        context_->Dispatch(1, 1, 1);
        ID3D11UnorderedAccessView* no_work = nullptr;
        context_->CSSetUnorderedAccessViews(3, 1, &no_work, nullptr);
        UINT dispatches = 1;
        if (sun_on && sun_soft) { // the pixel programs read the per-tuft shadow only with soft shadows
            context_->CSSetShaderResources(55, 1, gc_work_srv_.GetAddressOf());
            context_->CSSetShader(gc_shade_cs_[sun_far ? 1 : 0].Get(), nullptr, 0);
            context_->DispatchIndirect(gc_work_.Get(), 0);
            context_->CSSetShaderResources(55, 1, no_stage);
            ++dispatches;
        }
        if (sun_maps && (c.pass[1] | c.pass[2]) && gc_caster_list_cs_ && gc_caster_args_uav_ && gc_caster_slot_uav_) {
            ID3D11UnorderedAccessView* lists[2]{gc_caster_args_uav_.Get(), gc_caster_slot_uav_.Get()};
            context_->CSSetUnorderedAccessViews(6, 2, lists, nullptr);
            context_->CSSetShaderResources(55, 1, gc_work_srv_.GetAddressOf());
            context_->CSSetShader(gc_caster_list_cs_.Get(), nullptr, 0);
            context_->DispatchIndirect(gc_work_.Get(), 0);
            context_->CSSetShaderResources(55, 1, no_stage);
            ++dispatches;
        }
        context_->CSSetUnorderedAccessViews(0, 8, no_uavs, nullptr);
        return dispatches;
    };
    // A map's per-cell clumps (gcClumpCS): baked only when its key changes,
    // with that map's inputs and frame constants bound. False: no texture.
    const auto bake_clumps = [&](GcClumpGrid& grid, UINT cells_x, UINT cells_y, std::uint64_t key) {
        if (grid.key == key && grid.w == cells_x && grid.h == cells_y) return true;
        if (!grid.srv || grid.w != cells_x || grid.h != cells_y) {
            grid = {};
            D3D11_TEXTURE2D_DESC td{}; td.Width = cells_x; td.Height = cells_y; td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &texture)) ||
                FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, &grid.srv)) ||
                FAILED(device_->CreateUnorderedAccessView(texture.Get(), nullptr, &grid.uav))) { grid = {}; return false; }
            grid.w = cells_x; grid.h = cells_y;
        }
        ID3D11ShaderResourceView* no_clumps = nullptr;
        context_->CSSetShaderResources(85, 1, &no_clumps);
        context_->CSSetUnorderedAccessViews(5, 1, grid.uav.GetAddressOf(), nullptr);
        context_->CSSetShader(gc_clump_cs_.Get(), nullptr, 0);
        context_->Dispatch((cells_x + 7) / 8, (cells_y + 7) / 8, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        context_->CSSetUnorderedAccessViews(5, 1, &no_uav, nullptr);
        grid.key = key;
        return true;
    };
    // The active map: each window cell tested once (gcCellsCS) into per-class
    // job lists, split into rounds (gcScanCS); per class and round its three
    // stages. Returns the dispatches issued.
    const auto active_pass = [&]() {
        UINT dispatches = 0;
        context_->CSSetShaderResources(85, 1, gc_clump_.srv.GetAddressOf());
        context_->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
        const UINT zero[4]{};
        context_->ClearUnorderedAccessViewUint(gc_cell_count_uav_.Get(), zero);
        ID3D11ShaderResourceView* rule_class = gc_rule_class_srv_.Get();
        context_->CSSetShaderResources(59, 1, &rule_class);
        context_->CSSetShaderResources(61, 1, gc_cell_mask_srv_.GetAddressOf());
        ID3D11UnorderedAccessView* cells_out[4]{gc_cell_count_uav_.Get(), uavs[4], nullptr, gc_cell_job_uav_.Get()};
        context_->CSSetUnorderedAccessViews(3, 4, cells_out, nullptr);
        context_->CSSetShader((gc_cell_masks_desert_ ? gc_cells_desert_cs_ : gc_cells_cs_).Get(), nullptr, 0);
        context_->Dispatch((UINT((x1 - x0) * (y1 - y0)) + 63) / 64, 1, 1);
        ID3D11UnorderedAccessView* scan_out[5]{nullptr, uavs[4], nullptr, nullptr, gc_round_uav_.Get()};
        context_->CSSetUnorderedAccessViews(3, 5, scan_out, nullptr);
        ID3D11ShaderResourceView* scan_in[3]{gc_cell_job_srv_.Get(), nullptr, gc_cell_count_srv_.Get()};
        context_->CSSetShaderResources(56, 3, scan_in);
        context_->CSSetShader(gc_scan_cs_.Get(), nullptr, 0);
        context_->Dispatch(kPlaceClassCount, 1, 1);
        ID3D11UnorderedAccessView* no_round = nullptr;
        context_->CSSetUnorderedAccessViews(7, 1, &no_round, nullptr);
        ID3D11ShaderResourceView* place_in[2]{gc_cell_job_srv_.Get(), gc_round_srv_.Get()};
        context_->CSSetShaderResources(56, 2, place_in);
        dispatches += 2;
        for (const auto& counts : gc_stage_counts_) context_->UpdateSubresource(counts.Get(), 0, nullptr, stage_reset.data(), 0, 0);
        for (unsigned c = 0; c < kPlaceClassCount; ++c) {
            if (!class_rounds[c]) continue;
            context_->CSSetConstantBuffers(12, 1, gc_class_constants_[c].GetAddressOf());
            for (UINT round = 0; round < class_rounds[c]; ++round) {
                context_->CSSetConstantBuffers(13, 1, gc_round_constants_[round].GetAddressOf());
                // Cell jobs -> candidates (counts in gc_stage_counts_[0]).
                ID3D11UnorderedAccessView* place_out[5]{gc_stage_count_uav_[0].Get(), uavs[4], nullptr, nullptr, gc_candidate_uav_.Get()};
                context_->CSSetUnorderedAccessViews(3, 5, place_out, nullptr);
                const bool desert = c == 0 && gc_cell_masks_desert_; // Suslanger: the debris class's GC_DESERT programs
                context_->CSSetShader((desert ? gc_place_desert_cs_ : gc_stage_cs_[0][c]).Get(), nullptr, 0);
                context_->DispatchIndirect(gc_rounds_.Get(), (c * kGcMaxRounds + round) * 16);
                stages_23((c * kGcMaxRounds + round) * 16, gc_stage_cs_[1][c].Get(), (desert ? (active_trails ? gc_build_desert_cs_ : gc_build_desert_still_cs_) : gc_stage_cs_[active_trails ? 2 : 3][c]).Get());
                dispatches += 3;
            }
        }
        context_->CSSetShaderResources(56, 6, no_stage);
        // Hosted plants: the host records into their mesh pools (u0-u2, u4, u5).
        if (hosted && gc_hosted_count_ && gc_hosted_srv_) {
            ID3D11UnorderedAccessView* hosted_out[3]{nullptr, uavs[4], gc_shade_input_uav_.Get()};
            context_->CSSetUnorderedAccessViews(3, 3, hosted_out, nullptr);
            context_->CSSetShaderResources(65, 1, gc_hosted_srv_.GetAddressOf());
            context_->CSSetShader(gc_hosted_cs_.Get(), nullptr, 0);
            context_->Dispatch((gc_hosted_count_ + 63) / 64, 1, 1);
            context_->CSSetShaderResources(65, 1, no_stage);
            ++dispatches;
        }
        return dispatches + finish_pass();
    };
    // A neighbour map: its cells and stage 1 over every rule in one dispatch,
    // then the all-rules habitat and build (no trails on neighbour maps).
    const auto neighbour_pass = [&](UINT groups_x, UINT groups_y, ID3D11ShaderResourceView* masks, ID3D11ShaderResourceView* clumps, bool desert) {
        context_->CSSetShaderResources(61, 1, &masks);
        context_->CSSetShaderResources(85, 1, &clumps);
        context_->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
        context_->CSSetConstantBuffers(12, 1, gc_class_constants_[0].GetAddressOf()); // stage counters of class 0, round 0
        context_->CSSetConstantBuffers(13, 1, gc_round_constants_[0].GetAddressOf());
        for (const auto& counts : gc_stage_counts_) {
            const D3D11_BOX box{0, 0, 0, 16, 1, 1};
            context_->UpdateSubresource(counts.Get(), 0, &box, stage_reset.data(), 0, 0);
        }
        ID3D11UnorderedAccessView* place_out[5]{gc_stage_count_uav_[0].Get(), uavs[4], nullptr, nullptr, gc_candidate_uav_.Get()};
        context_->CSSetUnorderedAccessViews(3, 5, place_out, nullptr);
        context_->CSSetShader((desert ? gc_neighbour_desert_cs_ : gc_neighbour_cs_).Get(), nullptr, 0);
        context_->Dispatch(groups_x, groups_y, 1);
        stages_23(0, gc_habitat_all_cs_.Get(), (desert ? gc_build_all_desert_cs_ : gc_build_all_cs_).Get());
        ID3D11ShaderResourceView* no_masks = nullptr;
        context_->CSSetShaderResources(61, 1, &no_masks);
        context_->CSSetShaderResources(85, 1, &no_masks);
        return 3 + finish_pass();
    };
    // The active map's clumps: baked again only when its masks, paint or
    // colour source (terrain 2.0) change.
    if (gc_cell_masks_desert_ && !bake_clumps(gc_clump_, (ambient_tiles_x_ + 1) / 2, (ambient_tiles_y_ + 1) / 2,
            gc_hash(gc_hash(gc_cell_masks_key_, gc_painted_frame_), c.quality[2] != 0 ? gc_hash(gc_t2_key_, gc_t2_valid_ ? 1u : 0u) : 0u)))
        return fail("EID3D11 ground cover: clump map unavailable; ground cover omitted.");
    const UINT place_dispatches = active_pass();
    ID3D11ShaderResourceView* no_srvs[18]{};
    context_->CSSetShaderResources(85, 1, no_srvs);
    context_->CSSetShaderResources(27, 18, no_srvs);
    context_->CSSetShaderResources(47, 1, no_srvs);
    context_->CSSetShaderResources(48, 1, no_srvs);
    context_->CSSetShaderResources(51, 1, no_srvs);
    context_->CSSetShaderResources(9, 1, no_srvs);
    unbind_cs_placement();
    context_->CSSetShader(nullptr, nullptr, 0);
    perf_native_compute_dispatches_ += place_dispatches; native_frame_stats_.native_compute_dispatches += place_dispatches;

    // Draw into the world colour (AO ambient share alongside, like world pixels).
    // Its own scope: placement (with the mask and trail passes) and the lit
    // draws scale with different settings (density vs. pixels and shading).
    const auto sampling = world_texture_sampler(D3DTFN_LINEAR, D3DTFG_LINEAR, D3DTFP_LINEAR,
        D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, true, 1u << configured_integer(debug_overlay_.config(), "anisotropy", 3));
    auto& sampler = sampler_states_[sampling.key];
    if (!sampler && FAILED(device_->CreateSamplerState(&sampling.description, &sampler)))
        return fail("EID3D11 ground cover: material sampler unavailable; ground cover omitted.");
    gc_wrap_ = sampler;
    transition_profile_pass("ground_cover_draw");
    const bool write_ambient = ao_ambient_rtv_ && rtv_.Get() == scene_composite_.target();
    ao_ambient_written_ |= write_ambient;
    // Cover reads and writes the temporal sun-shadow history like world pixels.
    const bool history = prepare_shadow_history();
    ID3D11RenderTargetView* targets[3]{rtv_.Get(), history ? shadow_history_rtv_[shadow_history_current_index_].Get() : nullptr,
                                       write_ambient ? ao_ambient_rtv_.Get() : nullptr};
    context_->OMSetRenderTargets(write_ambient ? 3u : history ? 2u : 1u, targets, dsv_.Get());
    ID3D11ShaderResourceView* history_srvs[2]{history ? shadow_history_srv_[shadow_history_previous_index_].Get() : nullptr,
                                              history ? shadow_history_depth_srv_.Get() : nullptr};
    context_->PSSetShaderResources(20, 2, history_srvs);
    D3D11_VIEWPORT viewport = target_viewport(); context_->RSSetViewports(1, &viewport);
    context_->RSSetState(gc_raster_.Get()); context_->OMSetDepthStencilState(gc_depth_.Get(), 0);
    const float factor[4]{1, 1, 1, 1}; context_->OMSetBlendState(gc_blend_.Get(), factor, ~0u);
    context_->IASetInputLayout(nullptr); context_->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
    context_->IASetIndexBuffer(gc_indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->GSSetShader(nullptr, nullptr, 0);
    // Permutations per mesh kind; point shadows only when a light has a
    // shadow slot this frame (otherwise the test never passes).
    bool point_shadows = false;
    for (const auto& light : native_point_lights_) point_shadows |= light.shadow_slots[0] > 0;
    // masked: the active map's cover went through the depth prepass and the
    // world's mask pass (its material pass tests EQUAL and reads the mask).
    bool masked = false;
    const auto bind_mesh_shaders = [&](unsigned mesh, bool neighbour) {
        const unsigned kind = gc_mesh_kind_[mesh];
        const unsigned trails = !neighbour && snow_trails ? 1u : 0u; // no snow trails on neighbour maps
        context_->VSSetShader(hosted_mesh(mesh) ? gc_hosted_vs_[point_shadows ? 1 : 0].Get() :
                              gc_vs_[kind == 3 ? 2 + trails : point_shadows ? 1 : 0].Get(), nullptr, 0);
        if (kind == 5) // plant cards: [sun state * 2 + ambient occlusion], masked after
            context_->PSSetShader((art_mesh(mesh) ? gc_hosted_ps_ : gc_plant_ps_)[(masked && !neighbour ? 10 : sun_state * 2) +
                                  (write_ambient ? 1u : 0u)].Get(), nullptr, 0);
        else if (masked && !neighbour)
            context_->PSSetShader(kind == 3 ? gc_ps_[44 + (point_shadows ? 2u : 0u) + trails].Get()
                                            : gc_ps_[(kind == 4 ? 58 : 38 + kind * 2) + (write_ambient ? 1u : 0u)].Get(), nullptr, 0);
        else
            context_->PSSetShader(kind == 3 ? gc_ps_[30 + ((sun_on ? 2u : 0u) + (point_shadows ? 1u : 0u)) * 2 + trails].Get()
                                            : gc_ps_[((kind == 4 ? 24 : kind * 5) + sun_state) * 2 + (write_ambient ? 1u : 0u)].Get(), nullptr, 0);
        // Piles read terrain 2.0 through s9 (terrain2Sampler, the contact sampler); other cover samples gcWrap there.
        ID3D11SamplerState* s9 = kind == 3 && contact_sampler_ ? contact_sampler_.Get() : gc_wrap_.Get();
        context_->PSSetSamplers(9, 1, &s9);
    };
    bind_owned_sky_pixel_inputs();  // borderFogColor reads the sky probe
    context_->VSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
    context_->PSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
    ID3D11SamplerState* samplers[2]{gc_clamp_.Get(), gc_wrap_.Get()};
    context_->VSSetSamplers(8, 2, samplers); context_->PSSetSamplers(8, 2, samplers);
    // Pixel inputs stay below t25: the entire point-shadow page range is live.
    ID3D11ShaderResourceView* pixel_inputs[5]{ambient_ground_srv_.Get(), ground_cover_color_srv(),
        gc_bark_srv_.Get(), gc_stone_srv_.Get(), gc_object_srv_.Get()};
    context_->PSSetShaderResources(0, 5, pixel_inputs);
    // The plant cards' atlases (kind 5; tree02 is t2).
    ID3D11ShaderResourceView* plant_art[3]{gc_plant_srv_[0].Get(), gc_plant_srv_[1].Get(), gc_plant_srv_[2].Get()};
    context_->PSSetShaderResources(22, 3, plant_art);
    context_->PSSetShaderResources(60, 1, gc_plant_srv_[3].GetAddressOf());
    context_->PSSetShaderResources(121, 1, gc_hosted_art_srv_.GetAddressOf()); // hosted models' own art (art 5)
    context_->PSSetShaderResources(123, 1, gc_cave_art_srv_.GetAddressOf());   // the cave colonies' (art 6)
    context_->PSSetShaderResources(8,1,&snow_srv);
    ID3D11ShaderResourceView* snow_art[2]{contact_maps_.tiles.Get(),contact_maps_.atlas.Get()};
    context_->PSSetShaderResources(15,2,snow_art);
    bind_terrain2_cache(); // piles on terrain 2.0 read the material cache (t116-t118, s15)
    // Shared world light, sun cascades, point lights and atmosphere.
    context_->PSSetConstantBuffers(1, 1, native_world_lighting_constants_.GetAddressOf());
    context_->PSSetConstantBuffers(2, 1, native_shadow_constants_.GetAddressOf());
    context_->PSSetConstantBuffers(5, 1, native_point_light_constants_.GetAddressOf());
    context_->PSSetConstantBuffers(6, 1, shadow_history_constants_.GetAddressOf());
    context_->PSSetShaderResources(9, 1, native_shadow_depth_srv_.GetAddressOf()); context_->PSSetShaderResources(64, 1, native_shadow_range_srv_.GetAddressOf());
    ID3D11ShaderResourceView* point_lights = native_point_lights_.empty() ? nullptr : native_point_light_srv_.Get();
    context_->PSSetShaderResources(18, 1, &point_lights);
    ID3D11ShaderResourceView* point_light_grid = native_point_lights_.empty() ? nullptr : native_point_light_grid_srv_.Get();
    context_->PSSetShaderResources(17, 1, &point_light_grid);
    std::array<ID3D11ShaderResourceView*,PointShadowTextureLayout::array_bindings> point_views{};
    for(std::size_t i=0;i<native_point_shadow_pages_.size();++i)point_views[i]=native_point_shadow_pages_[i].srv.Get();
    context_->PSSetShaderResources(PointShadowTextureLayout::first_srv,static_cast<UINT>(point_views.size()),point_views.data());
    context_->PSSetSamplers(2, 1, native_point_shadow_sampler_.GetAddressOf());
    context_->PSSetSamplers(1, 1, native_shadow_sampler_.GetAddressOf());
    context_->PSSetSamplers(4, 1, native_shadow_far_sampler_.GetAddressOf());
    context_->PSSetSamplers(10, 1, native_shadow_gather_sampler_.GetAddressOf());
    (void)bind_world_fog();
    // Per instance and frame (gcPrepCS): fog, atmosphere and cloud shadow at
    // the tuft's mid height (the world's fog constants, froxels, sky probe and
    // cloud shadow, from their owners exactly as bind_world_fog binds them for
    // the pixel stage) and the wind sway. Runs after each placement pass,
    // before its draws; it unbinds the compute slots it used.
    const auto prep_pass = [&](bool neighbour) {
        ID3D11ShaderResourceView* no_vs_inputs[2]{};
        context_->VSSetShaderResources(3, 2, no_vs_inputs); // the pool and its draw inputs are written
        context_->CSSetConstantBuffers(10, 1, fog_frame_constants_.GetAddressOf());
        context_->CSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
        ID3D11ShaderResourceView* views[3]{sky_inputs_active_ ? sky_shadow_srv_.Get() : nullptr,
                                           fog_volume_active_ ? fog_integrated_srv_.Get() : nullptr,
                                           sky_inputs_active_ ? sky_probe_srv_[sky_index_].Get() : nullptr};
        context_->CSSetShaderResources(10, 3, views);
        context_->CSSetSamplers(7, 1, fog_sampler_.GetAddressOf());
        ID3D11UnorderedAccessView* uavs_prep[7]{gc_instance_uav_.Get(), gc_args_uav_.Get(), nullptr, nullptr, nullptr, nullptr, gc_draw_input_uav_.Get()};
        context_->CSSetUnorderedAccessViews(0, 7, uavs_prep, nullptr);
        context_->CSSetShaderResources(55, 1, gc_work_srv_.GetAddressOf());
        context_->CSSetShaderResources(70, 1, &shelter_map);
        bind_cave_irradiance_stages(false, false, true); // the cave fog light and exit glow
        const unsigned fog_on = c.switches[1] > 0 ? 1u : 0u, cloud_on = fog_cloud_visible_ ? 1u : 0u;
        context_->CSSetShader(gc_prep_cs_[(neighbour ? 4u : 0u) + fog_on * 2 + cloud_on].Get(), nullptr, 0);
        context_->DispatchIndirect(gc_work_.Get(), 0);
        context_->CSSetShader(nullptr, nullptr, 0);
        ID3D11ShaderResourceView* no_views[3]{}; ID3D11UnorderedAccessView* no_prep_uavs[7]{};
        ID3D11Buffer* no_buffer = nullptr; ID3D11SamplerState* no_sampler = nullptr;
        context_->CSSetShaderResources(55, 1, no_views);
        context_->CSSetShaderResources(70, 1, no_views);
        context_->CSSetUnorderedAccessViews(0, 7, no_prep_uavs, nullptr);
        context_->CSSetShaderResources(10, 3, no_views);
        context_->CSSetConstantBuffers(10, 1, &no_buffer);
        context_->CSSetSamplers(7, 1, &no_sampler);
        ID3D11ShaderResourceView* no_cave[5]{};context_->CSSetShaderResources(80, 5, no_cave);
        context_->CSSetConstantBuffers(5, 1, &no_buffer);
        ++perf_native_compute_dispatches_; ++native_frame_stats_.native_compute_dispatches;
    };
    prep_pass(false);
    // Vertex inputs below t25 (GC_VS): ground, colour, meshes, pool, draw
    // inputs, snow trails; then the shared point lights and, with point
    // shadows, their cube pages and constants (per-vertex lamps).
    ID3D11ShaderResourceView* vs_srvs[7]{ambient_ground_srv_.Get(), ground_cover_color_srv(), gc_vertex_srv_.Get(), gc_instance_srv_.Get(),
                                         gc_draw_input_srv_.Get(), nullptr, snow_srv};
    context_->VSSetShaderResources(0, 7, vs_srvs);
    context_->VSSetShaderResources(69, 1, gc_hosted_vertex_srv_.GetAddressOf()); // hosted plants' vertices and indices
    context_->VSSetShaderResources(113, 1, gc_hosted_index_srv_.GetAddressOf());
    context_->VSSetShaderResources(17, 1, &point_light_grid);
    context_->VSSetShaderResources(18, 1, &point_lights);
    context_->VSSetConstantBuffers(5, 1, native_point_light_constants_.GetAddressOf());
    bind_cave_irradiance_stages(true, true, false); // per-vertex bounce, snow piles per pixel
    if (point_shadows) {
        context_->VSSetShaderResources(PointShadowTextureLayout::first_srv, static_cast<UINT>(point_views.size()), point_views.data());
        context_->VSSetConstantBuffers(2, 1, native_shadow_constants_.GetAddressOf());
        context_->VSSetSamplers(2, 1, native_point_shadow_sampler_.GetAddressOf());
    }
    // Depth prepass and the world's sun-shadow mask (renderer.cpp
    // resolve_world_shadow_mask): the cover
    // writes depth, the receiver record and the stencil mark with its
    // alpha test, the mask pass takes the sun and cloud shadow of the marked
    // pixels, and the material pass then shades with depth EQUAL, reading
    // the mask at PS t5. Neighbour cover keeps its own sun filter.
    masked = configured_boolean(debug_overlay_.config(), "depth_prepass", true) && fog_camera_valid_ && !scene_composited_ &&
        rtv_.Get() == scene_composite_.target() && dsv_.Get() == world_dsv_.Get() && prepass_rest_rtv_ && prepass_normal_rtv_ &&
        shadow_mask_rtv_ && world_depth_read_only_dsv_ && masked_depth_state_ && depth_srv_;
    if (masked) {
        transition_profile_pass("ground_cover_prepass");
        ID3D11RenderTargetView* prepass_targets[2]{prepass_rest_rtv_.Get(), prepass_normal_rtv_.Get()};
        context_->OMSetRenderTargets(2, prepass_targets, dsv_.Get());
        context_->OMSetDepthStencilState(prepass_depth_states_[1].Get(), 0x80); // the cover's LESS_EQUAL; stencil mark 0x80
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        for (unsigned mesh = 0; mesh < gm_count; ++mesh) {
            if (!gc_capacity_[0][mesh]) continue;
            const bool snow = gc_mesh_kind_[mesh] == 3, strand = gc_mesh_kind_[mesh] == 4, plant = gc_mesh_kind_[mesh] == 5;
            context_->VSSetShader(hosted_mesh(mesh) ? gc_hosted_depth_vs_.Get() :
                plant ? gc_plant_depth_vs_.Get() : gc_depth_vs_[snow ? 1u + (snow_trails ? 1u : 0u) : strand ? 3u : 0u].Get(), nullptr, 0);
            context_->PSSetShader(art_mesh(mesh) ? gc_hosted_depth_ps_.Get() :
                plant ? gc_plant_depth_ps_.Get() : gc_depth_ps_[snow ? 1 : strand ? 2 : 0].Get(), nullptr, 0);
            context_->VSSetConstantBuffers(12, 1, gc_draw_constants_[0][mesh].GetAddressOf());
            context_->PSSetConstantBuffers(12, 1, gc_draw_constants_[0][mesh].GetAddressOf());
            context_->DrawIndexedInstancedIndirect(gc_args_.Get(), mesh * 20u);
        }
        if (FAILED(resolve_world_shadow_mask())) masked = false; // nothing marked is read: the unmasked variants below
        // The mask pass rebinds the world targets and leaves these to the caller.
        context_->OMSetRenderTargets(write_ambient ? 3u : history ? 2u : 1u, targets, dsv_.Get());
        context_->PSSetShaderResources(0, 5, pixel_inputs);
        context_->PSSetShaderResources(22, 3, plant_art);
        context_->PSSetShaderResources(60, 1, gc_plant_srv_[3].GetAddressOf());
        context_->PSSetShaderResources(121, 1, gc_hosted_art_srv_.GetAddressOf());
        context_->PSSetShaderResources(123, 1, gc_cave_art_srv_.GetAddressOf());
        context_->PSSetShaderResources(20, 2, history_srvs);
        context_->PSSetConstantBuffers(1, 1, native_world_lighting_constants_.GetAddressOf());
        context_->PSSetConstantBuffers(2, 1, native_shadow_constants_.GetAddressOf());
        context_->PSSetConstantBuffers(6, 1, shadow_history_constants_.GetAddressOf());
        context_->PSSetShaderResources(9, 1, native_shadow_depth_srv_.GetAddressOf()); context_->PSSetShaderResources(64, 1, native_shadow_range_srv_.GetAddressOf());
        context_->PSSetSamplers(1, 1, native_shadow_sampler_.GetAddressOf());
        context_->PSSetSamplers(4, 1, native_shadow_far_sampler_.GetAddressOf());
        context_->PSSetSamplers(10, 1, native_shadow_gather_sampler_.GetAddressOf());
        context_->PSSetSamplers(8, 2, samplers);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); context_->IASetInputLayout(nullptr);
        context_->IASetIndexBuffer(gc_indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
        context_->RSSetViewports(1, &viewport); context_->RSSetState(gc_raster_.Get());
        context_->OMSetBlendState(gc_blend_.Get(), factor, ~0u);
        context_->OMSetDepthStencilState(masked ? masked_depth_state_.Get() : gc_depth_.Get(), 0);
        transition_profile_pass("ground_cover_draw");
    }
    UINT draws = 0;
    for (unsigned mesh = 0; mesh < gm_count; ++mesh) {
        if (!gc_capacity_[0][mesh]) continue;
        bind_mesh_shaders(mesh, false);
        context_->VSSetConstantBuffers(12, 1, gc_draw_constants_[0][mesh].GetAddressOf());
        context_->PSSetConstantBuffers(12, 1, gc_draw_constants_[0][mesh].GetAddressOf());
        context_->DrawIndexedInstancedIndirect(gc_args_.Get(), mesh * 20u);
        ++draws;
    }
    if (history && draws) shadow_history_written_ = true;
    // Sun shadow casters (ground_cover_shadows): the next frame's shadow pass
    // runs before this pass and draws this placement, then each neighbour
    // map's (gc_record_casters after its draws), under the same rules. Every
    // pass writes its own pool region and resets only the shared counts, so
    // each keeps its counts and frame constants and its casters draw in place
    // (follow-ups: in one shared region the neighbour passes overwrote
    // the active map's large cover, and neighbour cover cast nothing).
    const int cover_shadows = configured_integer(debug_overlay_.config(), "ground_cover_shadows", 1);
    for (auto& pass : gc_neighbour_casters_) pass.ready = false;
    if (cover_shadows > 0)
        gc_shadow_ready_ = gc_record_casters(gc_main_casters_, &c, UINT(sizeof(c)), ambient_ground_srv_.Get());
    profiler_.add_draw(draws, draws); profiler_.add_batch(draws);
    // Neighbour maps: the same rules on each neighbour's own grids at its
    // world origin, thinner (kNeighbourCoverDensity) and far meshes only; no
    // units, trails or object footprints. Placed into the same pool after the
    // active draws (the pool is sized by the largest pass of the frame).
    if (!gc_neighbours_.empty()) {
        transition_profile_pass("ground_cover_neighbours");
        context_->OMSetDepthStencilState(gc_depth_.Get(), 0); // neighbour cover: no prepass, its own sun filter
        UINT neighbour_draws = 0;
        apply_neighbour_tile_families();
        for (std::size_t index = 0; index < gc_neighbours_.size();) {
            auto& n = gc_neighbours_[index];
            ++index;
            const float nx = float(n.tiles_x) * 2, ny = float(n.tiles_y) * 2;
            const float low = n.lowest + n.origin[2], high = n.highest + n.origin[2];
            float corner_reach = 0;
            for (unsigned k = 0; k < 4; ++k) {
                const float dx = n.origin[0] + (k & 1 ? nx : 0) - eye[0], dy = n.origin[1] + (k & 2 ? ny : 0) - eye[1];
                const float dz = std::max(std::abs(low - eye[2]), std::abs(high - eye[2]));
                corner_reach = std::max(corner_reach, std::sqrt(dx * dx + dy * dy + dz * dz));
            }
            const float neighbour_reach = std::min({visible_ground_reach(inverse, eye, low, high, INFINITY, INFINITY), corner_reach, cover_limit});
            CellWindow w;
            if (!neighbour_cover_window(eye, n.origin, neighbour_reach, nx, ny, kCellSize, w)) continue;
            // Nothing where the neighbour seam fog is full (neighbour_fog_hides).
            if (!neighbour_cover_fog_window(n.origin, kCellSize, neighbour_fog_world(), w)) continue;
            GroundCoverConstants nc = c;
            for (unsigned k = 0; k < gm_count; ++k) { nc.capacity[k] = gc_capacity_[index][k]; nc.base[k] = gc_base_[index][k]; }
            nc.snow_materials[0]=std::uint32_t(n.contact.ready);
            nc.snow_materials[1]=std::uint32_t(n.contact.ready>>32);
            nc.snow_materials[2]=terrain2_table_entry(n.contact_map);
            nc.window[0] = float(w.x0); nc.window[1] = float(w.y0); nc.window[2] = float(w.x1 - w.x0);
            nc.grid[0] = float(n.tiles_x); nc.grid[1] = float(n.tiles_y);
            nc.quality[1] = quality.density * kNeighbourCoverDensity;
            nc.quality[2] = 0.f; // Terrain 2.0 is the active map's (its class shares are not the neighbour's)
            // Outdoor neighbours of the same allod: its region's zone, never a cave.
            nc.quality[3] = float(ambient::classify_zone(n.name.c_str(), false, environment.region));
            nc.switches[2] = desert_clump_presence(n.name);
            // The piece's raw edges, as its terrain and decorations fog (fog_edges).
            std::memcpy(nc.fog_range, n.fog_band.data(), sizeof(nc.fog_range));
            nc.view[0] = neighbour_reach; nc.view[3] = 0; nc.far_thin[2] = 0;
            std::memset(nc.trail_step, 0, sizeof(nc.trail_step));
            nc.snow_window[3] = 0; // no snow trails on neighbour maps
            nc.origin[0] = n.origin[0]; nc.origin[1] = n.origin[1]; nc.origin[2] = n.origin[2]; nc.origin[3] = 1;
            nc.pass[0] = UINT(index) * gm_count * 8; // index is this neighbour's position + 1
            // Its per-cell rule masks bound its candidates (all rules in one round).
            {
                const std::uint64_t key = gc_hash(gc_hash(n.type_epoch, zones_key), n.tile_classes.size());
                if (key != n.masks_key) {
                    n.masks = gc_cell_rule_masks(n.tile_classes, n.tiles_x, n.tiles_y, zones, n.origin.data());
                    n.masks_desert = gc_masks_hold_desert(n.masks);
                    n.mask_srv.Reset();
                    if (FAILED(make_grid_srv(device_.Get(), (n.tiles_x + 1) / 2, (n.tiles_y + 1) / 2, kGcRuleMaskFormat, n.masks.data(),
                            UINT((n.tiles_x + 1) / 2 * sizeof(GcRuleMask)), n.mask_srv)))
                        return fail("EID3D11 ground cover: neighbour cell rule masks unavailable; ground cover omitted.");
                    n.masks_key = key;
                }
            }
            UINT neighbour_bound = 0;
            {
                // Every rule in one class (the rule table is constant).
                static const auto all_rules = [] {
                    std::array<std::vector<std::uint32_t>, kPlaceClassCount> rules;
                    for (std::uint32_t r = 0; r < rule_table().size(); ++r) rules[0].push_back(r);
                    return rules;
                }();
                neighbour_bound = gc_window_bounds(n.masks, (n.tiles_x + 1) / 2, eye, w.x0, w.y0, w.x1, w.y1, n.lowest, n.highest, c.planes,
                    n.origin.data(), quality.density * kNeighbourCoverDensity, quality.distance, all_rules)[0];
            }
            if (!neighbour_bound) continue; // nothing can place in its visible cells: no pass, no draws
            if (FAILED(gc_ensure_stage_buffers(neighbour_bound)))
                return fail("EID3D11 ground cover: neighbour placement buffer allocation failed; ground cover omitted.");
            nc.stage[0] = gc_candidate_capacity_; nc.stage[1] = gc_survivor_capacity_;
            D3D11_MAPPED_SUBRESOURCE neighbour_mapped{};
            if (FAILED(context_->Map(gc_frame_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &neighbour_mapped))) break;
            std::memcpy(neighbour_mapped.pData, &nc, sizeof(nc)); context_->Unmap(gc_frame_constants_.Get(), 0);
            // The pool is written again: no stage may still read it as input.
            ID3D11ShaderResourceView* no_vs[2]{};
            context_->VSSetShaderResources(3, 2, no_vs);
            context_->UpdateSubresource(gc_args_.Get(), 0, nullptr, gc_args_template_.data(), 0, 0);
            ID3D11ShaderResourceView* neighbour_srvs[18]{nullptr, nullptr, n.area.Get(), n.height.Get(), n.ground.Get(),
                n.fields.Get(), n.color.Get(), gc_rule_srv_.Get(), nullptr,
                nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, n.type.Get(), nullptr};
            context_->CSSetShaderResources(27, 18, neighbour_srvs);
            context_->CSSetShaderResources(47, 1, n.trees.GetAddressOf());
            context_->CSSetConstantBuffers(2, 1, native_shadow_constants_.GetAddressOf());
            context_->CSSetShaderResources(9, 1, native_shadow_depth_srv_.GetAddressOf());
            context_->CSSetSamplers(10, 1, native_shadow_gather_sampler_.GetAddressOf());
            context_->CSSetConstantBuffers(6, 1, shadow_history_constants_.GetAddressOf());
            context_->CSSetConstantBuffers(11, 1, gc_frame_constants_.GetAddressOf());
            context_->CSSetSamplers(8, 1, gc_clamp_.GetAddressOf());
            if (profiler_.pass_active()) profiler_.sub_scope("neighbour_placement");
            // Its clumps: baked once (its paint is complete once prepared).
            if (n.masks_desert && !bake_clumps(n.clump, (n.tiles_x + 1) / 2, (n.tiles_y + 1) / 2, n.masks_key))
                return fail("EID3D11 ground cover: neighbour clump map unavailable; ground cover omitted.");
            const UINT neighbour_dispatches = neighbour_pass(UINT(w.x1 - w.x0), UINT(w.y1 - w.y0), n.mask_srv.Get(),
                n.masks_desert ? n.clump.srv.Get() : nullptr, n.masks_desert);
            context_->CSSetShaderResources(27, 18, no_srvs);
            context_->CSSetShaderResources(47, 1, no_srvs);
            context_->CSSetShaderResources(9, 1, no_srvs);
            unbind_cs_placement();
            context_->CSSetShader(nullptr, nullptr, 0);
            perf_native_compute_dispatches_ += neighbour_dispatches; native_frame_stats_.native_compute_dispatches += neighbour_dispatches;
            prep_pass(true);
            if (profiler_.pass_active()) profiler_.sub_scope("neighbour_draw");
            ID3D11ShaderResourceView* neighbour_vs[7]{n.ground.Get(), n.color.Get(), gc_vertex_srv_.Get(), gc_instance_srv_.Get(),
                                                      gc_draw_input_srv_.Get(), nullptr, nullptr};
            context_->VSSetShaderResources(0, 7, neighbour_vs);
            ID3D11ShaderResourceView* no_trail = nullptr;
            context_->PSSetShaderResources(0, 1, n.ground.GetAddressOf());
            context_->PSSetShaderResources(1, 1, n.color.GetAddressOf());
            context_->PSSetShaderResources(4, 1, &no_trail); // no object footprints on neighbours
            context_->PSSetShaderResources(5, 1, &no_trail);
            ID3D11ShaderResourceView* neighbour_art[2]{n.contact.tiles.Get(),n.contact.atlas.Get()};
            context_->PSSetShaderResources(15,2,neighbour_art);
            for (unsigned mesh = 0; mesh < gm_count; ++mesh) {
                if (!gc_capacity_[index][mesh]) continue;
                bind_mesh_shaders(mesh, true);
                context_->VSSetConstantBuffers(12, 1, gc_draw_constants_[index][mesh].GetAddressOf());
                context_->PSSetConstantBuffers(12, 1, gc_draw_constants_[index][mesh].GetAddressOf());
                context_->DrawIndexedInstancedIndirect(gc_args_.Get(), mesh * 20u);
                ++neighbour_draws;
            }
            if (cover_shadows > 0) {
                if (gc_neighbour_casters_.size() < gc_neighbours_.size()) gc_neighbour_casters_.resize(gc_neighbours_.size());
                gc_record_casters(gc_neighbour_casters_[index - 1], &nc, UINT(sizeof(nc)), n.ground.Get());
            }
        }
        profiler_.add_draw(neighbour_draws, neighbour_draws); profiler_.add_batch(neighbour_draws);
    }
    if (gc_readback_pending_ < gc_count_readback_.size()) { // all in flight: this frame's count is not read back
        context_->CopyResource(gc_count_readback_[(gc_readback_head_ + gc_readback_pending_) % UINT(gc_count_readback_.size())].Get(), gc_counts_.Get());
        ++gc_readback_pending_;
    }
    ID3D11ShaderResourceView* no_zones=nullptr;
    context_->CSSetShaderResources(50,1,&no_zones);
    // Restore the slots this pass bound beyond the caller's state guard.
    ID3D11ShaderResourceView* empty[7]{};
    context_->VSSetShaderResources(0, 7, empty);
    context_->VSSetShaderResources(17, 2, empty);
    context_->PSSetShaderResources(0, 6, empty);
    context_->PSSetShaderResources(15, 2, empty);
    context_->PSSetShaderResources(22, 3, empty);
    context_->PSSetShaderResources(60, 1, empty);
    point_views.fill(nullptr);
    context_->PSSetShaderResources(PointShadowTextureLayout::first_srv,static_cast<UINT>(point_views.size()),point_views.data());
    if (point_shadows) {
        context_->VSSetShaderResources(PointShadowTextureLayout::first_srv, static_cast<UINT>(point_views.size()), point_views.data());
        ID3D11Buffer* no_shadow_constants = nullptr; context_->VSSetConstantBuffers(2, 1, &no_shadow_constants);
        ID3D11SamplerState* no_point_sampler = nullptr; context_->VSSetSamplers(2, 1, &no_point_sampler);
    }
    context_->PSSetShaderResources(8, 1, empty);
    context_->PSSetShaderResources(17, 2, empty);
    context_->PSSetShaderResources(20, 2, empty);
    ID3D11Buffer* no_buffers[2]{};
    context_->VSSetConstantBuffers(11, 2, no_buffers); context_->PSSetConstantBuffers(11, 2, no_buffers);
    context_->VSSetConstantBuffers(5, 1, no_buffers);
    context_->PSSetConstantBuffers(5, 2, no_buffers);
    ID3D11SamplerState* no_samplers[2]{};
    context_->VSSetSamplers(8, 2, no_samplers); context_->PSSetSamplers(8, 2, no_samplers); context_->PSSetSamplers(4, 1, no_samplers);
    context_->PSSetSamplers(10, 1, no_samplers);
    context_->PSSetSamplers(2, 1, no_samplers);
    context_->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
    scene_updated_ = true;
    // The placement rejects every unpainted ground texel: no colour, no cover.
    if (gc_color_unpainted_)
        return skip(gc_material_state_.empty() ? "no terrain tile materials to colour" :
                    gc_paint_failure_ ? gc_paint_failure_ : "terrain atlases not painted yet");
    gc_skip_reason_ = nullptr; gc_skip_reported_ = false;
    return S_OK;
    } catch (const std::bad_alloc&) {
        return fail("EID3D11 ground cover: CPU allocation failed; ground cover omitted.");
    }
}


// Snow trails (snow_trails.h) of one cover frame, on either backend: the
// segments to stamp (gc_snow_segment_input_), the activity tiles, the field
// window and the frame constants the cover and the update read. The GPU
// field itself (ping-pong targets, stamp and recovery) stays per backend.
Renderer::SnowTrailFrame Renderer::advance_snow_trails(double seconds, const float eye[3], const float inverse[16],
                                                      float lowest, float highest) {
    // Snow trails (snow_trails.h): one capsule per walking unit from its
    // previous cover frame position, joined by lifecycle id; recovery on the
    // same game seconds as the cover trail. Maps without snow ground keep no
    // field (terrain then reads none).
    if (gc_snow_map_generation_ != ambient_map_generation_) {
        gc_snow_map_generation_ = ambient_map_generation_;
        gc_snow_map_ = std::any_of(ambient_area_.begin(), ambient_area_.end(), [](std::uint8_t v) { return (v & 15u) == ambient::area_snow; });
        gc_snow_valid_ = false; gc_snow_tracks_.clear(); gc_snow_seconds_ = -1; gc_snow_tiles_ = {}; gc_snow_history_.clear();
    }
    const float snow_dt = gc_snow_seconds_ >= 0 ? float(std::max(seconds - gc_snow_seconds_, 0.0)) : 0.f;
    gc_snow_seconds_ = seconds;
    gc_snow_segment_input_.clear();
    // Trail ground: snow, or soft sand families once the map's families load.
    // precipitation_surface off (the Lowest preset): no tracks in snow or sand.
    const bool trail_map = configured_boolean(debug_overlay_.config(), "precipitation_surface", true) &&
        (gc_snow_map_ || snow_cover_ > .02f || (gc_soft_sand_ && gc_sand_generation_ == ambient_map_generation_));
    if (trail_map && gc_unit_trails_.size() == gc_unit_input_.size()) {
        for (std::size_t k = 0; k < gc_unit_input_.size(); ++k) {
            const auto& unit = gc_unit_input_[k];
            const std::uint64_t id = gc_unit_trails_[k].id;
            float from[2]{unit[0], unit[1]}, along = 0;
            auto track = std::find_if(gc_snow_tracks_.begin(), gc_snow_tracks_.end(), [&](const SnowTrack& t) { return t.id == id; });
            if (track == gc_snow_tracks_.end()) { gc_snow_tracks_.push_back({id, unit[0], unit[1], native_frame_index_, 0, unit[0], unit[1], 0}); }
            else {
                const float dx = unit[0] - track->x, dy = unit[1] - track->y, step = std::sqrt(dx * dx + dy * dy);
                if (step <= snow_trails::kLongestStep) { from[0] = track->x; from[1] = track->y; along = track->along; }
                // Path distance keys the trail's irregularity; wrapped to keep float precision.
                track->along = std::fmod(along + (step <= snow_trails::kLongestStep ? step : 0.f), 4096.f);
                if (track->along < along) along -= 4096.f;
                track->x = unit[0]; track->y = unit[1]; track->frame = native_frame_index_;
                // History: the path in 0.4 m steps (a placed unit starts afresh).
                if (step > snow_trails::kLongestStep) { track->hx = unit[0]; track->hy = unit[1]; track->hal = track->along; }
                else if (std::hypot(unit[0] - track->hx, unit[1] - track->hy) >= .4f) {
                    const auto stored = snow_trails::body_shape(gc_unit_trails_[k].half_extent, unit[3]);
                    gc_snow_history_.push_back({{{track->hx, track->hy}, {unit[0], unit[1]}, stored.half_width, stored.depth, stored.berm,
                        track->hal, snow_trails::unit_seed(id), {}}, seconds});
                    track->hx = unit[0]; track->hy = unit[1]; track->hal = track->along;
                }
            }
            const auto shape = snow_trails::body_shape(gc_unit_trails_[k].half_extent, unit[3]);
            gc_snow_segment_input_.push_back({{from[0], from[1]}, {unit[0], unit[1]}, shape.half_width, shape.depth, shape.berm, along,
                snow_trails::unit_seed(id), {}});
        }
        // Units the game does not show still leave the prints it shows: join
        // each such maker's visible prints in creation order, so its trail
        // lasts exactly as long as its prints. Shown walkers stamp live above.
        std::sort(gc_snow_prints_.begin(), gc_snow_prints_.end(), [](const FootprintTrailPoint& a, const FootprintTrailPoint& b) {
            return a.id != b.id ? a.id < b.id : a.tick < b.tick; });
        for (std::size_t k = 0; k < gc_snow_prints_.size(); ++k) {
            const auto& print = gc_snow_prints_[k];
            if (std::any_of(gc_unit_trails_.begin(), gc_unit_trails_.end(), [&](const GroundUnitTrail& t) { return t.id == print.id; })) continue;
            float from[2]{print.x, print.y};
            if (k > 0 && gc_snow_prints_[k - 1].id == print.id &&
                std::hypot(print.x - gc_snow_prints_[k - 1].x, print.y - gc_snow_prints_[k - 1].y) <= snow_trails::kLongestPrintGap) {
                from[0] = gc_snow_prints_[k - 1].x; from[1] = gc_snow_prints_[k - 1].y;
            }
            // Stable path distance from world position along the step (no
            // per-maker history): continuous across gently turning prints.
            const float dx = print.x - from[0], dy = print.y - from[1], l = std::hypot(dx, dy);
            const float along = std::fmod(l > 1e-4f ? (from[0] * dx + from[1] * dy) / l : from[0], 4096.f);
            const auto shape = snow_trails::body_shape(print.half_extent, 0);
            gc_snow_segment_input_.push_back({{from[0], from[1]}, {print.x, print.y}, shape.half_width, shape.depth, shape.berm, along,
                snow_trails::unit_seed(print.id), {}});
        }
    }
    // Fire burn (renderer_fire_burn.cpp): burning ground melts the snow as a
    // walker presses it, on the trails' own rules: one stamp each frame while
    // it burns (a fireball's disk, a fire wall's strip), remembered once in
    // the history (so it refills on the trails' clock and comes back when the
    // window returns). Its path distance puts the footstep dimples off it.
    if (trail_map && fire_burn_bound_) {
        const double now = fire_burn_values_[0];
        for (auto& b : fire_burns_) {
            if (now - b.start > fire_burn_values_[6]) continue;
            if (b.kind == 4) continue;   // the lightning wall runs over the snow
            const float hw = b.kind != 2 ? .8f * b.radius : 1.2f;
            // The trough deepens over the fire's first 1.5 game seconds (the
            // field keeps the deepest stamp), as the snow cover melts in
            // (native_shader.h): a full-depth stamp at once snapped the ground
            // snow away (user, cand-1128: the melt still looked instant on the
            // ground). Remembered once it is full.
            const float melt_in = float(std::clamp((now - b.start) / 1.5, 0.0, 1.0));
            const float ramp = melt_in * melt_in * (3 - 2 * melt_in);
            if (ramp <= 0) continue;
            const snow_trails::Segment melt{{b.x - b.wx, b.y - b.wy}, {b.x + b.wx, b.y + b.wy}, hw, .3f * ramp, .03f * ramp, 1.2f * hw, 0x5eed1u, {}};
            gc_snow_segment_input_.push_back(melt);
            if (!b.melted && ramp >= 1) { b.melted = true; gc_snow_history_.push_back({melt, seconds}); }
        }
        // A burning tree melts the snow around its trunk while its crown
        // burns, deepening over 1.5 game seconds as above.
        for (const auto& tree : fire_trees_) {
            if (tree.ignite < 0 || now < tree.ignite || now - tree.ignite > 2.0 * fire_burn_values_[2]) continue;
            const float melt_in = float(std::clamp((now - tree.ignite) / 1.5, 0.0, 1.0)), ramp = melt_in * melt_in * (3 - 2 * melt_in);
            gc_snow_segment_input_.push_back({{tree.x, tree.y}, {tree.x, tree.y}, 1.4f, .3f * ramp, .03f * ramp, 1.7f, 0x5eed2u, {}});
        }
    }
    // The game's campfires and fires (fire_campfires_, last frame's draws):
    // a soft, shallow dip in the snow round them for as long as they burn,
    // campfires always - three nested discs 3-7 cm deep, no berm (the trail
    // field keeps the deepest), so the snow is just a little lower near the
    // fire with no ring edge and the logs keep standing in it (user,
    // cand-1128: the melt ring round campfires was too pronounced).
    if (trail_map && !fire_campfires_.empty())
        for (const auto& c : fire_campfires_)
            for (const auto& [radius, depth] : {std::pair{2.4f, .03f}, std::pair{1.8f, .05f}, std::pair{1.2f, .07f}})
                gc_snow_segment_input_.push_back({{c[0], c[1]}, {c[0], c[1]}, radius, depth, 0.f, radius, 0x5eed3u, {}});
    fire_campfires_.clear();
    // A unit not seen this frame starts a new trail where it reappears.
    gc_snow_tracks_.erase(std::remove_if(gc_snow_tracks_.begin(), gc_snow_tracks_.end(),
        [&](const SnowTrack& t) { return t.frame != native_frame_index_; }), gc_snow_tracks_.end());
    // The window follows the ground at the middle of the view (at the mean
    // height of the units, else the terrain's mid height), in whole texels.
    float snow_centre[2]{eye[0], eye[1]};
    {
        float plane = .5f * (lowest + highest);
        if (!gc_unit_input_.empty()) { plane = 0; for (const auto& unit : gc_unit_input_) plane += unit[2]; plane /= float(gc_unit_input_.size()); }
        float far_point[4]{};
        for (unsigned r = 0; r < 4; ++r) far_point[r] = inverse[r * 4 + 2] + inverse[r * 4 + 3];
        if (std::abs(far_point[3]) > 1e-12f) {
            const float d[3]{far_point[0] / far_point[3] - eye[0], far_point[1] / far_point[3] - eye[1], far_point[2] / far_point[3] - eye[2]};
            if (d[2] < -1e-6f && plane < eye[2]) {
                const float t = std::min((plane - eye[2]) / d[2], 1.f);
                if (std::isfinite(t)) { snow_centre[0] = eye[0] + d[0] * t; snow_centre[1] = eye[1] + d[1] * t; }
            }
        }
    }
    const auto snow_origin = snow_trails::window_origin(snow_centre[0], snow_centre[1]);
    // Activity tiles: a moved window keeps each world tile's clock and
    // rewrites every tile twice (both ping-pong textures); steps mark the
    // tiles they reach. Nothing runs, and nothing reads the field, while no
    // tile is active (no trail anywhere near the view).
    if (gc_snow_valid_ && snow_origin != gc_snow_origin_) {
        gc_snow_tiles_.shift((snow_origin[0] - gc_snow_origin_[0]) / int(snow_trails::kTileTexels),
                             (snow_origin[1] - gc_snow_origin_[1]) / int(snow_trails::kTileTexels));
        gc_snow_full_writes_ = 2;
    }
    if (!gc_snow_valid_) { gc_snow_tiles_ = {}; gc_snow_full_writes_ = 2; }
    // Trail history: steps fully filled in are dropped. When the window moves
    // or the field is rebuilt (no tile was active), every remembered step
    // inside the new window is stamped again at its recovered depth (the
    // recovery's closed form, (v + 0.018) e^(-age/90) - 0.018, snowTrailRecover),
    // so a trail the window dropped comes back on re-entry instead of as
    // untouched snow (2bea38da user note). Steps still in the field take the
    // MAX with it.
    {
        const auto recovered = [](float v, double age) {
            return std::max(float((double(v) + .018) * std::exp(-age / 90.0) - .018), 0.f);
        };
        gc_snow_history_.erase(std::remove_if(gc_snow_history_.begin(), gc_snow_history_.end(), [&](const SnowTrailHistory& h) {
            const double age = seconds - h.seconds;
            return age < 0 || (recovered(h.segment.depth * 1.35f, age) <= 0.f && recovered(h.segment.berm, age) <= 0.f);
        }), gc_snow_history_.end());
        if (trail_map && (!gc_snow_valid_ || snow_origin != gc_snow_origin_)) {
            const float x0 = float(snow_origin[0]) * snow_trails::kTexel, y0 = float(snow_origin[1]) * snow_trails::kTexel;
            const float extent = float(snow_trails::kSide) * snow_trails::kTexel;
            for (const auto& h : gc_snow_history_) {
                const double age = seconds - h.seconds;
                if (age <= 0) continue;  // this frame's steps are stamped live
                const float reach = 2.3f * h.segment.half_width;
                if (std::max(h.segment.a[0], h.segment.b[0]) + reach < x0 || std::min(h.segment.a[0], h.segment.b[0]) - reach > x0 + extent ||
                    std::max(h.segment.a[1], h.segment.b[1]) + reach < y0 || std::min(h.segment.a[1], h.segment.b[1]) - reach > y0 + extent)
                    continue;
                auto segment = h.segment;
                segment.depth = recovered(h.segment.depth, age); segment.berm = recovered(h.segment.berm, age);
                if (segment.depth > 0.f || segment.berm > 0.f) gc_snow_segment_input_.push_back(segment);
            }
        }
    }

    for (const auto& segment : gc_snow_segment_input_) gc_snow_tiles_.touch(segment, snow_origin, seconds);
    const auto snow_tiles = gc_snow_tiles_.mask(seconds, false);
    const bool snow_update = trail_map && (snow_tiles[0] | snow_tiles[1] | snow_tiles[2] | snow_tiles[3]) != 0;
    if (!snow_update) gc_snow_valid_ = false;
    SnowTrailFrame frame;
    frame.update = snow_update; frame.origin = snow_origin; frame.tiles = snow_tiles; frame.centre = {snow_centre[0], snow_centre[1]};
    frame.window[0] = float(snow_origin[0]) * snow_trails::kTexel; frame.window[1] = float(snow_origin[1]) * snow_trails::kTexel;
    frame.window[2] = 1.f / snow_trails::kTexel; frame.window[3] = snow_update ? float(snow_trails::kSide) : 0.f;
    frame.step[0] = float(snow_origin[0] - gc_snow_origin_[0]); frame.step[1] = float(snow_origin[1] - gc_snow_origin_[1]);
    // Trails fill in faster while it snows (up to 4x in a heavy fall).
    frame.step[2] = snow_dt * (1.f + 3.f * precipitation_snow_visible_);
    // Snow build-up cover: grass whitens and trails cut it on any ground.
    frame.step[3] = snow_cover_;
    frame.write = gc_snow_full_writes_ ? std::array<std::uint32_t, 4>{~0u, ~0u, ~0u, ~0u} : gc_snow_tiles_.mask(seconds, true);
    return frame;
}

// The soft shelter map rows (gcShelterRow) of the rain shelter slice, for
// the snow kept on grass under roofs and crowns (t70, either backend).
void Renderer::gc_shelter_rows(float (&rows)[3][4]) const noexcept {
    const auto& m = native_rain_slice_.world_to_light;
    rows[0][0] = m[0]; rows[0][1] = m[1]; rows[0][2] = m[3]; rows[0][3] = 1.f;
    rows[1][0] = m[4]; rows[1][1] = m[5]; rows[1][2] = m[7];
    rows[2][0] = std::abs(m[10]) > 1e-9f ? -1.f / m[10] : 0.f; rows[2][1] = m[11] * rows[2][0];
    rows[2][3] = native_shelter_soft_valid_ ? 0.f : 1.f;  // the raw map serves (filter unavailable, logged)
    rows[1][3] = shelter_fill_;  // the crown fill-in
}

// Sun shadow casters of the ground cover (ground_cover_shadows; the shadow
// pass of a close map, renderer_shadows.cpp). The pass runs before this
// frame's cover placement, so it draws the previous frame's active-map
// placement: per-mesh counts and frame constants kept after its draws. 1:
// the large meshes; 2: every mesh except the strands (kelp, seagrass: alpha-
// cut cards under or at the water) and the far meshes (placed beyond the
// close maps; the neighbour passes re-place them into the same pool).
// The cover meshes that cast sun shadows at a ground_cover_shadows level:
// 1 the large cover, 2 every mesh but strands. At 2 the far tuft pools cast
// too, with their near mesh (gc_shadow_near_mesh): a tuft's shadow keeps its
// shape and never vanishes when its visible mesh switches (follow-up).
// Snow and sand piles (pixel kind 3) never cast: a low dome resting on the
// ground draws the sun filter's width as a dark ring around its whole
// footprint (every tap inside it reads the pile above the ground plane),
// an outline on the same-coloured ground; their own facing shades the lee.
// Hosted plants (a reported issue 3c): this frame's host records of the zone's
// hosting rules (bridge_hosted_plants), and each hosted mesh's active-map pool
// grown to hold every host of it (the demand readback keeps it right after).
// gcHostedCS's limits, both backends: fog_control[2] where the
// camera pass culls the hosts (the nearer of the draw distance and full fog,
// 0 when no fog frame ran), fog_control[3] the static objects' LOD pixel
// limit or hosted_lod's forced level as -(level + 1) (diagnostic).
void Renderer::hosted_plant_constants(float* fog_control) const noexcept {
    fog_control[2] = fog_cull_frame_ + 1 >= native_frame_index_ ? terrain_lod_hidden_distance_ : 0.f;
    const int forced = configured_integer(debug_overlay_.config(), "hosted_lod", 0);
    fog_control[3] = forced > 0 ? -float(forced) : native_lod_error_px_;
}
bool Renderer::gc_prepare_hosted() noexcept {
    // Player switch (Low and Lowest off): no host walk, upload, pool or
    // draw. Their buffers go and their pools empty (a pool without capacity
    // is never drawn or cast); turning it on uploads them again.
    if (!configured_boolean(debug_overlay_.config(), "hosted_plants", true)) {
        if (gc_hosted_uploaded_ != UINT64_MAX || gc_hosted_count_) {
            gc_hosted_.Reset(); gc_hosted_srv_.Reset(); gc_hosted_vertices_.Reset(); gc_hosted_vertex_srv_.Reset();
            gc_hosted_indices_.Reset(); gc_hosted_index_srv_.Reset(); gc_hosted_art_srv_.Reset();
            gc12_.hosted.reset(); gc12_.hosted_vertices.reset(); gc12_.hosted_indices.reset(); gc12_.hosted_art.reset();
            gc_hosted_frame_ = {}; gc_hosted_uploaded_ = UINT64_MAX; gc_hosted_count_ = 0; release_hosted_tiers();
        }
        for (auto& pass : gc_capacity_)
            for (unsigned mesh = gm_first_hosted; mesh < gm_count; ++mesh)
                if (pass[mesh]) { pass[mesh] = 0; gc_grow_ = true; }
        return false;
    }
    bool zone = false;
    for (const auto& kind : kHostedKinds) zone |= ((kind.zones >> ambient_zone_) & 1u) != 0;
    if (!zone) return false;
    {const frame_acct::Scope accounted(frame_acct::ours_gc_hosted);
     if (!bridge_hosted_plants(int(ambient_zone_), gc_hosted_frame_)) return false;}
    if (gc_capacity_.empty()) { gc_capacity_.resize(1); gc_base_.resize(1); }
    // Instances a pool may take: per record its level's chunks in each pool
    // it can draw (a reduced level is never larger than its model; a reported issue).
    std::array<UINT, gm_count - gm_first_hosted> hosts{};
    if (const HostedPlantData* data = hosted_plant_data())
        for (const auto& record : gc_hosted_frame_.records) {
            const auto& model = data->models[record.model];
            hosts[model.kind] += hosted_chunks(model.indices);
            for (unsigned t = 1; t <= 2; ++t)
                hosts[hosted_tier_mesh(model.kind, t) - gm_first_hosted] += hosted_chunks(model.indices); // a tier is never larger
        }
    for (unsigned k = 0; k < hosts.size(); ++k) {
        auto& capacity = gc_capacity_[0][gm_first_hosted + k];
        if (hosts[k] && capacity < hosts[k] + 16) { capacity = hosts[k] + 16; gc_grow_ = true; }
    }
    return !gc_hosted_frame_.records.empty();
}

std::uint64_t Renderer::gc_shadow_caster_mask(int level) const noexcept {
    if (level <= 0) return 0;
    std::uint64_t meshes = 0;
    for (unsigned mesh = 0; mesh < gm_count; ++mesh) {
        const bool large = ((gc_large_mesh_mask_ >> mesh) & 1u) != 0;
        if (hosted_mesh(mesh) && !hosted_casts(mesh)) continue;
        if (gc_mesh_kind_[mesh] != 3 && gc_mesh_kind_[mesh] != 4 && (level >= 2 || large))
            meshes |= std::uint64_t(1) << mesh;
    }
    return meshes;
}

// One placement pass's casters for the next frame's shadow pass: its frame
// constants and ground (its caster list and instances stay in its own pool
// region). False leaves the pass unready: it casts nothing.
bool Renderer::gc_record_casters(GcCasterPass& pass, const void* constants, UINT constant_bytes,
                                 ID3D11ShaderResourceView* ground) noexcept {
    pass.ready = false;
    if (!pass.frame && FAILED(make_buffer(device_.Get(), constant_bytes, D3D11_BIND_CONSTANT_BUFFER, 0, 0, nullptr, pass.frame))) {
        pass.frame.Reset(); return false;
    }
    context_->UpdateSubresource(pass.frame.Get(), 0, nullptr, constants, 0, 0);
    pass.ground = ground;
    pass.ready = true;
    return true;
}

void Renderer::draw_ground_cover_shadows(UINT slice) noexcept {
    // The slice's constants are bound by the caller; its own caster lists are drawn.
    if (slice >= 3) return;
    const auto& config = debug_overlay_.config();
    const int level = configured_integer(config, "ground_cover_shadows", 1);
    if (level <= 0 || configured_integer(config, "ground_cover", 2) <= 0 ||
        !gc_shadow_vs_ || !gc_vertex_srv_ || !gc_indices_)
        return;
    const std::uint64_t meshes = gc_shadow_caster_mask(level);
    if (!meshes) return;
    if (profiler_.pass_active()) profiler_.sub_scope(level >= 2 ? "ground_cover_all" : "ground_cover_large");
    context_->VSSetShaderResources(2, 1, gc_vertex_srv_.GetAddressOf());
    context_->IASetInputLayout(nullptr); context_->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
    context_->IASetIndexBuffer(gc_indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // Two-sided like the cover's own pass; depth only, the map's depth test.
    context_->RSSetState(gc_raster_.Get()); context_->OMSetDepthStencilState(gc_depth_.Get(), 0);
    context_->PSSetShader(nullptr, nullptr, 0);
    context_->VSSetShader(gc_shadow_vs_.Get(), nullptr, 0);
    // Plant cards cast through their alpha test (kind 5): their art and sampler.
    ID3D11ShaderResourceView* plant_art[5]{gc_bark_srv_.Get(), gc_plant_srv_[0].Get(), gc_plant_srv_[1].Get(), gc_plant_srv_[2].Get(),
                                          gc_plant_srv_[3].Get()};
    context_->PSSetShaderResources(2, 1, &plant_art[0]);
    context_->PSSetShaderResources(22, 3, &plant_art[1]);
    context_->PSSetShaderResources(60, 1, &plant_art[4]);
    context_->PSSetSamplers(9, 1, gc_wrap_.GetAddressOf());
    bool plant_bound = false, hosted_bound = false;
    context_->VSSetShaderResources(69, 1, gc_hosted_vertex_srv_.GetAddressOf()); // hosted plants' vertices and indices
    context_->VSSetShaderResources(113, 1, gc_hosted_index_srv_.GetAddressOf());
    UINT draws = 0;
    // One pass: every caster mesh's list, from its own pool region.
    ID3D11ShaderResourceView* pool[2]{gc_instance_srv_.Get(), gc_draw_input_srv_.Get()};
    context_->VSSetShaderResources(3, 2, pool);
    context_->VSSetShaderResources(66, 1, gc_caster_slot_srv_[slice].GetAddressOf());
    const auto draw_pass = [&](const GcCasterPass& pass, unsigned index) {
        if (!pass.ready || !pass.ground || !pass.frame || index >= gc_pass_count_ || index >= gc_caster_args_passes_) return;
        context_->VSSetShaderResources(0, 1, pass.ground.GetAddressOf());
        context_->VSSetConstantBuffers(11, 1, pass.frame.GetAddressOf());
        context_->PSSetConstantBuffers(11, 1, pass.frame.GetAddressOf()); // the plant art's presence (gcSwitches.w)
        for (unsigned mesh = 0; mesh < gm_count; ++mesh) {
            if (!((meshes >> mesh) & 1u) || !gc_capacity_[index][mesh] || !gc_draw_constants_[index][mesh]) continue;
            const bool plant = gc_mesh_kind_[mesh] == 5, hosted = hosted_mesh(mesh);
            if (plant != plant_bound || hosted != hosted_bound) {
                plant_bound = plant; hosted_bound = hosted;
                context_->VSSetShader(hosted ? gc_hosted_shadow_vs_.Get() : plant ? gc_plant_shadow_vs_.Get() : gc_shadow_vs_.Get(), nullptr, 0);
                context_->PSSetShader(plant ? gc_plant_shadow_ps_.Get() : nullptr, nullptr, 0);
            }
            context_->VSSetConstantBuffers(12, 1, gc_draw_constants_[index][mesh].GetAddressOf());
            context_->DrawIndexedInstancedIndirect(gc_caster_args_.Get(), ((index * 3 + slice) * gm_count + mesh) * 20u);
            ++draws;
        }
    };
    if (gc_shadow_ready_ && gc_instance_srv_ && gc_draw_input_srv_ && gc_caster_slot_srv_[slice] && gc_caster_args_) {
        draw_pass(gc_main_casters_, 0);
        for (std::size_t p = 0; p < gc_neighbour_casters_.size(); ++p) draw_pass(gc_neighbour_casters_[p], unsigned(p + 1));
    }
    ID3D11ShaderResourceView* no_slots = nullptr;
    context_->VSSetShaderResources(66, 1, &no_slots);
    context_->VSSetShaderResources(69, 1, &no_slots); context_->VSSetShaderResources(113, 1, &no_slots);
    if (plant_bound) context_->PSSetShader(nullptr, nullptr, 0);
    ID3D11ShaderResourceView* no_art[5]{};
    context_->PSSetShaderResources(2, 1, no_art); context_->PSSetShaderResources(22, 3, no_art); context_->PSSetShaderResources(60, 1, no_art);
    ID3D11Buffer* no_frame = nullptr; context_->PSSetConstantBuffers(11, 1, &no_frame);
    if (profiler_.pass_active()) profiler_.add_sub_draw(draws, 0);
    ID3D11ShaderResourceView* empty[5]{};
    context_->VSSetShaderResources(0, 5, empty);
    ID3D11Buffer* no_buffers[2]{};
    context_->VSSetConstantBuffers(11, 2, no_buffers);
    context_->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
}

#include "renderer_ground_cover_d3d12.inl"

// ---- Ground cover on Terrain 2.0 (terrain2_cover.h) ----------------------

void append_terrain2_cover_programs(std::vector<ShaderProgram>& out) {
    const std::string& source = terrain2_cover_shader_source();
    out.push_back({{source.data(), source.size()}, "terrain2_cover", nullptr, "terrain2CoverCS", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3});
}

// From the active map's rows build: each drawn material cell's cover class
// (terrain2_cover_class: its family's style as update_terrain2_styles names
// it, and a plain slot's own terrain type), and per tile the classes of every
// grid vertex the 2.0 field can reach from it (the 3x3 vertices around a
// point warped by at most .41 tile: vertices within 2 tiles of the tile).
void Renderer::update_terrain2_cover_classes(const TerrainTileFamilies& families, const std::map<std::uint32_t, std::uint32_t>& cells,
    const std::vector<std::array<std::uint32_t, 4>>& rows, UINT w, UINT h) noexcept try {
    gc_t2_cell_class_srv_.Reset(); gc_t2_cell_class12_.reset(); gc_t2_tile_classes_.clear(); ++gc_t2_rows_generation_;
    if (rows.size() != std::size_t(w) * h || !w || !h) return;
    const auto terrain = retained_static_terrain_source_snapshot().terrain;
    std::array<std::uint8_t, 4096> classes; classes.fill(255);
    const auto style_of = [&](std::uint32_t family) {
        const auto name = families.names.find(family);
        return name != families.names.end() ? terrain2_style(name->second) : kTerrain2NoStyle;
    };
    const auto verified_bare = [&](std::uint32_t family) {
        return !families.placement_names.count(family) && terrain2_cover_bare_style(style_of(family));
    };
    struct CellFamily { std::uint32_t family; bool verified_bare; };
    std::map<std::uint32_t, CellFamily> family_of;
    for (const auto& [family, cell] : cells) {
        const auto found = family_of.emplace(cell & 4095u, CellFamily{family, false}).first;
        // Keep the original first-name style selection, but a verified bare
        // label on any shared donor cell must retain its existing exclusion.
        found->second.verified_bare |= verified_bare(family);
    }
    const auto vertex = [&](UINT vx, UINT vy) { // terrain2Vertex
        const UINT tx = std::min(vx, w - 1), ty = std::min(vy, h - 1);
        const auto& r = rows[std::size_t(ty) * w + tx];
        const std::uint32_t lane = vy > ty ? r[1] : r[0];
        return vx > tx ? lane >> 16 : lane & 65535u;
    };
    for (UINT vy = 0; vy <= h; ++vy) for (UINT vx = 0; vx <= w; ++vx) {
        const std::uint32_t c = vertex(vx, vy);
        if (c == terrain_tile_blend_none || classes[c & 4095u] != 255) continue;
        const std::uint32_t id = c & 4095u;
        const auto f = family_of.find(id);
        std::uint32_t family = f != family_of.end() ? f->second.family : 0;
        std::uint32_t style = f != family_of.end() ? style_of(family) : kTerrain2NoStyle;
        int area = -1; // a folded cell (no slot type of its own) takes its family's style
        bool authoritative_bare = true;
        if ((id >> 6) != terrain_tile_fold_page) {
            if (style == kTerrain2NoStyle && id < families.signatures.size()) {
                family = families.signatures[id][0];
                style = style_of(family);
            }
            if (terrain && id < terrain->tile_types.size()) area = int(gc_type_area(terrain->tile_types[id] & 15u));
            if ((area == 1 || area == 2) && id < families.signatures.size()) {
                const auto& g = families.signatures[id];
                const bool plain = g[0] && g[1] == g[0] && g[2] == g[0] && g[3] == g[0];
                if (plain && families.placement_names.count(family) && !verified_bare(g[0]) &&
                    (f == family_of.end() || !f->second.verified_bare))
                    authoritative_bare = false;
            }
        }
        classes[id] = terrain2_cover_class(style, area, authoritative_bare);
    }
    std::vector<std::uint8_t> tiles(std::size_t(w) * h, 0);
    for (UINT ty = 0; ty < h; ++ty) for (UINT tx = 0; tx < w; ++tx) {
        std::uint8_t bits = 0;
        for (int vy = int(ty) - 2; vy <= int(ty) + 3; ++vy) for (int vx = int(tx) - 2; vx <= int(tx) + 3; ++vx) {
            const std::uint32_t c = vertex(UINT(std::clamp(vx, 0, int(w))), UINT(std::clamp(vy, 0, int(h))));
            if (c != terrain_tile_blend_none && classes[c & 4095u] < 8) bits |= std::uint8_t(1u << classes[c & 4095u]);
        }
        tiles[std::size_t(ty) * w + tx] = bits;
    }
    if (d3d12_) {
        // D3D12: a typed buffer of R32_UINT (kD3D12BufferTyped stride 4), the same values.
        const std::vector<std::uint32_t> wide(classes.begin(), classes.end());
        D3D12BufferRef buffer;
        if (FAILED(d3d12_->create_buffer(wide.size() * 4, 4, kD3D12BufferTyped, buffer)) ||
            FAILED(d3d12_->write_buffer(*buffer, 0, wide.data(), wide.size() * 4))) {
            bridge_append_probe_event("ground_cover_terrain2", "omitted reason=cell_class_upload_failed (D3D12); no land cover on terrain 2.0");
            return;
        }
        gc_t2_cell_class12_ = std::move(buffer);
        gc_t2_tile_classes_ = std::move(tiles);
        return;
    }
    D3D11_BUFFER_DESC d{}; d.ByteWidth = UINT(classes.size()); d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA initial{classes.data(), 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    D3D11_SHADER_RESOURCE_VIEW_DESC view{}; view.Format = DXGI_FORMAT_R8_UINT; view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = UINT(classes.size());
    if (FAILED(device_->CreateBuffer(&d, &initial, &buffer)) || FAILED(device_->CreateShaderResourceView(buffer.Get(), &view, &gc_t2_cell_class_srv_))) {
        gc_t2_cell_class_srv_.Reset();
        bridge_append_probe_event("ground_cover_terrain2", "omitted reason=cell_class_upload_failed; no land cover on terrain 2.0");
        return;
    }
    gc_t2_tile_classes_ = std::move(tiles);
} catch (...) { gc_t2_cell_class_srv_.Reset(); gc_t2_tile_classes_.clear(); }

void Renderer::release_ground_cover_terrain2() noexcept {
    gc_t2_classes_srv_.Reset(); gc_t2_color_srv_.Reset(); gc_t2_classes_uav_.Reset(); gc_t2_color_uav_.Reset();
    gc_t2_key_ = 0; gc_t2_valid_ = false;
}

// The active map's 2.0 class shares and colour map (terrain2CoverCS), once
// per change of what the 2.0 ground draws: its rows, copied atlas slices,
// baked heights, masks, quality path and layout. While terrain2 is on and
// they are not built, land cover is absent (no per-tile guess).
void Renderer::update_ground_cover_terrain2() noexcept try {
    const auto& config = debug_overlay_.config();
    const UINT tx = ambient_tiles_x_, ty = ambient_tiles_y_;
    const bool ready = !gc_t2_failed_ && tx && ty && tile_blend_rows_ && contact_maps_.tiles && contact_maps_.atlas && contact_maps_.pool >= 0 &&
                       terrain2_style_srv_ && gc_t2_cell_class_srv_ && gc_t2_tile_classes_.size() == std::size_t(tx) * ty &&
                       terrain_noise_srv_ && terrain_noise_sampler_ && terrain2_mask_sampler_ && gc_color_ && gc_clamp_ &&
                       // the styles: entry 0 of the map table (update_terrain2_table) holds the active map's
                       terrain2_table_count_ && terrain2_table_[0] == 0 && terrain2_map_.style_serial &&
                       terrain2_style_uploaded_[0] == terrain2_map_.style_serial;
    if (!ready) { if (gc_t2_classes_srv_ || gc_t2_color_srv_) release_ground_cover_terrain2(); return; }
    const bool low = !configured_terrain_material(config).height_blend;
    Terrain2CoverConstants k{};
    k.terrain2[0] = 1; k.terrain2[2] = float(terrain2_mask_bits_);
    k.maps[1][3] = 1;
    k.material[0] = configured_integer(config, "terrain_quality", 2) <= 1 ? float(0x100000) : 0.f; // T2_LEAN, as the ground draws
    k.material[2] = low ? 0.f : 1.f;
    k.material[3] = configured_integer(config, "terrain_quality", 2) <= 0 ? 1.f : 0.f; // T2_LOW, as the ground draws
    k.cliff[3] = tile_blend_margin_;
    k.copied[0] = std::uint32_t(contact_maps_.ready); k.copied[1] = std::uint32_t(contact_maps_.ready >> 32);
    std::memcpy(&k.maps[2][2], k.copied, sizeof(k.copied));
    k.layout[0] = terrain_layout_origin_[0]; k.layout[1] = terrain_layout_origin_[1];
    k.grid[0] = tx * kTerrain2CoverTexels; k.grid[1] = ty * kTerrain2CoverTexels; k.grid[2] = kTerrain2CoverTexels;
    {
        // Record 3 (terrain2.hlsl terrain2Index): the atlas range of its pool, the
        // map's own grid at t85 (first row 0), the atlas width.
        ComPtr<ID3D11Resource> resource; contact_maps_.tiles->GetResource(&resource);
        D3D11_TEXTURE2D_DESC grid{}; static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&grid);
        const std::uint32_t index[3]{contact_maps_.base | (std::uint32_t(contact_maps_.pool) << 16), grid.Width | (grid.Height << 16), 0};
        const float width = float(contact_maps_.width);
        std::memcpy(k.maps[3], index, sizeof(index)); std::memcpy(&k.maps[3][3], &width, sizeof(width));
    }
    std::uint64_t key = gc_hash(gc_hash(ambient_map_generation_, gc_t2_rows_generation_), terrain2_map_.baked.size());
    key = gc_hash(gc_hash(key, (terrain2_masks_srv_ ? 1u : 0u) | (terrain2_map_.height_srv ? 2u : 0u)), terrain2_map_.style_serial);
    {
        std::uint32_t words[sizeof(k) / 4]; std::memcpy(words, &k, sizeof(k));
        for (const std::uint32_t word : words) key = gc_hash(key, word);
    }
    if (key == gc_t2_key_ && gc_t2_valid_) return;
    const auto fail = [&](const char* reason) {
        release_ground_cover_terrain2(); gc_t2_failed_ = true;
        char text[160]; std::snprintf(text, sizeof(text), "omitted reason=%s; no land cover on terrain 2.0", reason);
        bridge_append_probe_event("ground_cover_terrain2", text);
    };
    if (!gc_t2_cs_) {
        std::vector<ShaderProgram> programs; append_terrain2_cover_programs(programs);
        ComPtr<ID3DBlob> code;
        if (FAILED(compile_shader(programs[0], &code)) ||
            FAILED(create_shader(device_.Get(), code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gc_t2_cs_)))
            return fail("shader");
        D3D11_BUFFER_DESC b{}; b.ByteWidth = sizeof(Terrain2CoverConstants); b.Usage = D3D11_USAGE_DEFAULT; b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device_->CreateBuffer(&b, nullptr, &gc_t2_constants_))) return fail("constants");
    }
    // The class shares (two RGBA8 slices) and the colour map (the per-tile
    // paint's format, size and mips, so every reader samples it the same).
    D3D11_TEXTURE2D_DESC color{}; gc_color_->GetDesc(&color);
    if (color.Width * 2 != k.grid[0] || color.Height * 2 != k.grid[1]) return fail("colour map layout");
    bool sized = false;
    if (gc_t2_classes_srv_) {
        ComPtr<ID3D11Resource> resource; gc_t2_classes_srv_->GetResource(&resource);
        D3D11_TEXTURE2D_DESC have{}; static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&have);
        sized = have.Width == k.grid[0] && have.Height == k.grid[1];
    }
    if (!sized) {
        release_ground_cover_terrain2();
        D3D11_TEXTURE2D_DESC d{}; d.Width = k.grid[0]; d.Height = k.grid[1]; d.MipLevels = 1; d.ArraySize = 2;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> classes, colours;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = d.Format; u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY; u.Texture2DArray.ArraySize = 2;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uc{}; uc.Format = color.Format; uc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, &classes)) ||
            FAILED(device_->CreateShaderResourceView(classes.Get(), nullptr, &gc_t2_classes_srv_)) ||
            FAILED(device_->CreateUnorderedAccessView(classes.Get(), &u, &gc_t2_classes_uav_)) ||
            FAILED(device_->CreateTexture2D(&color, nullptr, &colours)) ||
            FAILED(device_->CreateShaderResourceView(colours.Get(), nullptr, &gc_t2_color_srv_)) ||
            FAILED(device_->CreateUnorderedAccessView(colours.Get(), &uc, &gc_t2_color_uav_)))
            return fail("textures");
    }
    context_->UpdateSubresource(gc_t2_constants_.Get(), 0, nullptr, &k, 0, 0);
    ID3D11ShaderResourceView* nulls[3]{};
    context_->CSSetShaderResources(62, 1, nulls); // the placement's binding of the class shares
    // The map's grid and the terrain 2.0 pools (terrain2.hlsl t85-t93), the cell classes (t17).
    ID3D11ShaderResourceView* table[1 + 2 * kTerrain2Pools]{contact_maps_.tiles.Get()};
    for (unsigned p = 0; p < kTerrain2Pools; ++p) { table[1 + p] = terrain2_pools_[p].atlas_srv.Get(); table[1 + kTerrain2Pools + p] = terrain2_pools_[p].heights_srv.Get(); }
    ID3D11ShaderResourceView* classes = gc_t2_cell_class_srv_.Get();
    ID3D11ShaderResourceView* t2[3]{terrain2_masks_srv_.Get(), nullptr, terrain2_style_srv_.Get()};
    ID3D11ShaderResourceView* noise = terrain_noise_srv_.Get();
    context_->CSSetShaderResources(85, UINT(std::size(table)), table);
    context_->CSSetShaderResources(17, 1, &classes);
    context_->CSSetShaderResources(119, 3, t2);
    context_->CSSetShaderResources(122, 1, &noise);
    ID3D11SamplerState* samplers[3]{gc_clamp_.Get(), terrain_noise_sampler_.Get(), terrain2_mask_sampler_.Get()};
    context_->CSSetSamplers(9, 1, &samplers[0]); context_->CSSetSamplers(12, 1, &samplers[1]); context_->CSSetSamplers(14, 1, &samplers[2]);
    context_->CSSetConstantBuffers(0, 1, gc_t2_constants_.GetAddressOf());
    ID3D11UnorderedAccessView* uavs[2]{gc_t2_classes_uav_.Get(), gc_t2_color_uav_.Get()};
    context_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    context_->CSSetShader(gc_t2_cs_.Get(), nullptr, 0);
    context_->Dispatch(dispatch_groups(k.grid[0], 8), dispatch_groups(k.grid[1], 8), 1);
    ID3D11UnorderedAccessView* no_uavs[2]{};
    context_->CSSetUnorderedAccessViews(0, 2, no_uavs, nullptr);
    ID3D11ShaderResourceView* no_table[1 + 2 * kTerrain2Pools]{};
    context_->CSSetShaderResources(85, UINT(std::size(no_table)), no_table);
    context_->CSSetShaderResources(17, 1, nulls); context_->CSSetShaderResources(119, 3, nulls); context_->CSSetShaderResources(122, 1, nulls);
    ID3D11Buffer* no_buffer = nullptr; context_->CSSetConstantBuffers(0, 1, &no_buffer);
    context_->CSSetShader(nullptr, nullptr, 0);
    context_->GenerateMips(gc_t2_color_srv_.Get());
    gc_t2_key_ = key; gc_t2_valid_ = true;
    char text[160];
    std::snprintf(text, sizeof(text), "ready texels=%ux%u cells_baked=%zu slices=0x%llx", k.grid[0], k.grid[1],
                  terrain2_map_.baked.size(), static_cast<unsigned long long>(contact_maps_.ready));
    bridge_append_probe_event("ground_cover_terrain2", text);
} catch (...) { release_ground_cover_terrain2(); }

} // namespace owned
