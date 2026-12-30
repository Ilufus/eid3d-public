// Fur and hair prototype (F10 fur_mode: 0 off, 1 shells, 2 strands; fur.h).
//
// An additive pass at the end of a world native flush, over the unit records
// that carry a fur profile. It reads the records' prepared world vertices
// (nativeBuildCS output, t8) through their own index lists, so pose, morph
// and shape blending come from the owned figure path and nothing is
// re-evaluated. Off (fur_mode 0) creates, binds and draws nothing.
//
// Mode 1: shells (instanced offset layers, a jittered per-strand pattern,
// root-dark tips-light colour from the part's texture) plus silhouette fins
// (edge quads that grow only where the surface turns away from the camera),
// so the outline breaks.
// Mode 2: a shell undercoat plus strands. A compute pass counts each furry
// triangle's strands (density from area) into a
// compact list; the strands are camera-facing tapered ribbons combed
// head-to-tail and down, clumped into tufts, Kajiya-Kay lit, with pixel-
// coverage alpha. A unit's hair part grows thin strands on its own mesh,
// counted the same way, laid along the mesh's painted texture direction and
// bent with the surface's curvature, so locks and curls keep their shape,
// layered at several depths over a dark undercoat (the mesh shrunk inward;
// the mesh's own fragments are hidden by the submission), clumped, with
// shifted primary and coloured secondary highlights.
//
// Draws nothing on a contract failure (one log line each); never a vanilla path.

#include <set>
#include "fur.h"
#include "renderer.h"
#include "engine_bridge.h"
#include "world_texture_sampler.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace owned {
namespace {

constexpr char kFurShader[] = R"(
cbuffer FurDraw:register(b12){
 uint furInstance;uint furPreparedBase;uint furIndexOffset;uint furTriangles;
 uint furWorldState;uint2 furWorldGeneration;uint furNodeOffset;
 uint furNodeBase;uint furNodeCount;uint furPoseBase;uint furHeadNode;
 uint furTailNode;uint furShells;uint furStrandsPerTriangle;uint furSegments;
 float4 furHeadSphere;               // head part bounds in head-node space (w radius; 0 none)
 float furDensity;float furWidth;float furLengthScale;uint furKind; // kind 0 fur, 1 hair
 float2 furViewport;uint furListBase;uint furArgsOffset;
 uint furHairAxis;uint furDebug;uint2 furAxisPadding;  // hair: 0 along texture U, 1 along V; F10 fur_debug 4: fur drawn green
 uint2 furTextureRef;uint furFogEnable;uint furMotion;   // the record's nativePadding.xy (texture slice or bindless index, array flag); its fog; DLSS object motion
 float furBodyRadius;float furLodMin;float furLodFull;float furInterface; // LOD: creature radius; pixel radii of no / full detail; 1: an interface record
 float4 furFogColor;                 // the record's game fog colour, w its stock fog factor (default specular alpha)
 float4 furEmissive;                 // the record's material emissive: the game's highlight (visual_highlight.h)
 uint4 furStrandClasses[2];          // fur armour: the material classes that grow strands, one bit per class index
 uint furDepthHull;                  // 1: the hair depth hull (shell VS, kind 1, no colour)
 uint furCullMode;uint furRestOffset;uint furOrderBase; // the record's D3DCULL (1 none, 2 CW, 3 CCW); the rest pose rows in furNodes (0 none: hair only); the order table there
 uint4 furClassCoat[16];             // creature coats: each material class's coat factor, one byte per class (0 bare: horn, bone, eye; 32 = 1x)
};
// Per skeleton node: x length, y role, z hair border list start (-1 none);
// then the profile's hair border distances, four to an element.
StructuredBuffer<float4> furNodes:register(t96);
StructuredBuffer<uint4> furStrandList:register(t97); // per strand draw, per triangle: strands, strands before it
Texture2D<uint> furClasses:register(t98);            // fur armour: the atlas' material class per texel (S1)
// Fur armour (role 6): only texels of a strand class (fur, pelt) grow
// strands. No class texture bound reads 0 (no class): nothing grows.
bool furStrandTexel(float2 uv){
 uint w,h;furClasses.GetDimensions(w,h);
 if(w==0||h==0)return false;
 uint c=furClasses.Load(int3(int2(frac(uv)*float2(w,h)),0));
 return ((furStrandClasses[c>>7][(c>>5)&3]>>(c&31))&1u)!=0;
}
// A triangle wholly on fur: its corners, pulled a little toward the centre
// (a corner on an island's border reads the texel outside the layer).
bool furStrandTriangle(float2 a,float2 b,float2 c){
 float2 m=(a+b+c)/3;
 return furStrandTexel(lerp(a,m,.2))&&furStrandTexel(lerp(b,m,.2))&&furStrandTexel(lerp(c,m,.2));
}
SamplerState furSampler:register(s9);

float furHash(uint x){x^=x>>16;x*=0x7feb352du;x^=x>>15;x*=0x846ca68bu;x^=x>>16;return (x&0xffffffu)/16777216.0;}
float furHash2(float2 p){return frac(sin(dot(p,float2(127.1,311.7)))*43758.5453);}
float furSeconds(){return nativeTerrainClock.y*.0556;} // world segments: stops and scales with the game clock
float3 furNodePosition(uint node){NativePoseNode n=nativePoseNodes[node];return float3(n.row0.w,n.row1.w,n.row2.w);}
// The coat's shape is the creature's own: where fur points, how long it is and
// how it tufts are worked out once, in the rest pose, and every node carries
// its part's fur with it. A direction taken from the live head and tail nodes
// or the world's down re-combed the whole coat as the tail swung.
struct FurFrame{float3x3 turn;float3 live;float3 rest;float scale;float3 head;float3 tail;float3 forward;}; // turn: rest directions to the world
float4 furRestRow(uint node,uint row){return furNodes[furRestOffset+node*3+row];}
float3 furRestPosition(uint node){return float3(furRestRow(node,0).w,furRestRow(node,1).w,furRestRow(node,2).w);}
FurFrame furNodeFrame(uint node){
 FurFrame f;f.turn=float3x3(1,0,0,0,1,0,0,0,1);f.live=f.rest=f.head=f.tail=f.forward=0;f.scale=1;
 if(furRestOffset==0||node>=furNodeCount)return f;
 NativePoseNode m=nativePoseNodes[furPoseBase+node];
 float4 a=furRestRow(node,0),b=furRestRow(node,1),c=furRestRow(node,2);
 float liveScale=max(length(float3(m.row0.x,m.row1.x,m.row2.x)),1e-6),restScale=max(length(float3(a.x,b.x,c.x)),1e-6);
 f.turn=mul(float3x3(m.row0.xyz,m.row1.xyz,m.row2.xyz),transpose(float3x3(a.xyz,b.xyz,c.xyz)))/(liveScale*restScale);
 f.live=float3(m.row0.w,m.row1.w,m.row2.w);f.rest=float3(a.w,b.w,c.w);f.scale=restScale/liveScale;
 if(furHeadNode!=0xffffffffu&&furTailNode!=0xffffffffu){
  f.head=furRestPosition(furHeadNode);f.tail=furRestPosition(furTailNode);
  float3 d=f.head-f.tail;f.forward=dot(d,d)>1e-10?normalize(d):float3(0,0,0); // tail to head
 }
 return f;
}
bool furWorldCurrent(NativeInstance instance){
 NativeWorldState s=nativeWorldStates[furWorldState];
 return all(s.geometry==furWorldGeneration)&&all(s.pose==nativePoseGeneration(instance));
}
struct FurCorner{float3 p;float3 n;float2 uv;float len;float role;float3 dp;uint index;uint node;};
// Creature coats (roles 1-4): each corner's length takes its texel class's
// coat factor (the unit's region map: a zebra's sleek hide and its mane); a
// triangle touching a bare class (0: antlers, tusks, fangs, mouths, islands
// of the head part's art) grows none. Corners are read a little toward the
// centre (a corner on an island's border reads the texel outside). No class
// texture bound: every factor is 1.
float furCoatAt(float2 uv){
 uint w,h;furClasses.GetDimensions(w,h);
 if(w==0||h==0)return 1;
 uint c=furClasses.Load(int3(int2(frac(uv)*float2(w,h)),0));
 return ((furClassCoat[c>>4][(c>>2)&3]>>((c&3)*8))&255u)/32.;
}
bool furCoatTriangle(inout FurCorner c0,inout FurCorner c1,inout FurCorner c2){
 if(c0.role<.5||c0.role>4.5)return true;
 float2 m=(c0.uv+c1.uv+c2.uv)/3;
 float k0=furCoatAt(lerp(c0.uv,m,.2)),k1=furCoatAt(lerp(c1.uv,m,.2)),k2=furCoatAt(lerp(c2.uv,m,.2));
 c0.len*=k0;c1.len*=k1;c2.len*=k2;
 return min(k0,min(k1,k2))>0;
}
// The unit's sink into snow and sand trail troughs: the colour pass lowers
// every vertex of a unit by it (nativeFigureTrailSink), so fur and hair grow
// from the drawn surface. Without it hair floated above the sunk head by the
// trough depth (Ingos snow: fur_mode 3 vs 0 at the same paused frame).
// Each vertex entry takes it as the colour pass does: the same function in
// the same stage, with that pass's own bindings in the same flush, so hair
// sinks exactly with the body (furVertexTrailSink). The count pass keeps 0
// (a translation changes neither area nor winding). A sink computed once per
// draw in the count pass and handed to the vertex stages through the strand
// list came out 0 in most frames on an RTX 3070 under D3D11 while every input
// it read was right (probe): hair stood above the sunk head.
static float furTrailSink=0;
// An interface record (portrait, panel doll, outfit screen) stands in no
// trough: its pose is interface space, not the unit's world position.
float furVertexTrailSink(NativeInstance instance){return furInterface!=0?0:nativeFigureTrailSink(instance);}
// Length after the region rules (inference, fur.h), tapered, never cut: none
// on downward faces (belly) or on the front of the head (eyes, muzzle, mouth).
float furRegion(float3 n,float role,float3 forward){
 if(role>4.5)return 1;
 float k=lerp(.45,1,smoothstep(-.95,-.5,n.z));   // belly: short, never bare (dark patches)
 if(abs(role-2)<.5&&dot(forward,forward)>0)k*=1-smoothstep(0,.5,dot(n,forward));
 return k;
}
// The frame of a triangle's node (a triangle belongs to one part).
FurFrame furTriangleFrame(uint tri){
 uint index=nativeGeometry.Load(furIndexOffset+tri*12);
 return furNodeFrame(furNodeBase+nativeWorldVertices[furPreparedBase+index].partNode);
}
// A world point and direction in the rest pose (the trail sink is the draw's, not the pose's).
float3 furRestPoint(FurFrame f,float3 p){return f.rest+mul(p-float3(0,0,furTrailSink)-f.live,f.turn)*f.scale;}
float3 furRestDirection(FurFrame f,float3 d){return mul(d,f.turn);}
FurCorner furLoadCorner(uint tri,uint corner,FurFrame frame){
 uint index=nativeGeometry.Load(furIndexOffset+tri*12+corner*4);
 NativeWorldVertex w=nativeWorldVertices[furPreparedBase+index];
 FurCorner c;c.p=w.p.xyz+float3(0,0,furTrailSink);c.n=dot(w.normal.xyz,w.normal.xyz)>1e-12?normalize(w.normal.xyz):float3(0,0,1);c.uv=w.uv;
 uint node=furNodeBase+w.partNode;c.index=index;c.node=node;
 float4 f=0;if(node<furNodeCount)f=furNodes[furNodeOffset+node];
 c.role=f.y;c.len=f.x*furLengthScale*furRegion(furRestDirection(frame,c.n),f.y,frame.forward);
 // DLSS: where the vertex was last frame (the previous frame's copy of the
 // world vertices, same slot, same source vertex and part; nativeMotionVS).
 c.dp=0;
 [branch]if(furMotion!=0){
  NativeMotionVertex b=nativePreviousWorldVertices[furPreparedBase+index];
  // Only a vertex rewritten this frame carries the stamp in nativeMotionClock.z (storeNativeWorldVertex).
  uint stamp=asuint(nativeMotionClock.z);
  if(b.stamp==stamp&&b.identity==nativeMotionIdentity(w))c.dp=b.p-w.p.xyz;
 }
 return c;
}
// DLSS object motion of a fur point (furMotion: the motion targets are
// bound): its last-frame clip position (moved with its root vertex; the
// strand's own sway is not tracked) and the camera-only one.
void furMotionClips(float3 p,float3 dp,out float4 objectClip,out float4 cameraClip){
 objectClip=0;cameraClip=0;
 [branch]if(furMotion!=0){cameraClip=mul(nativeMotionPreviousClip,float4(p,1));objectClip=mul(nativeMotionPreviousClip,float4(p+dp,1));}
}
// Last frame's place of a coat point p grown from corner c, less p: its
// triangle's own turn since then carries the point's offset from the corner.
// With the corner's movement alone the tips of a turning part (a swinging
// tail) reprojected beside themselves and the upscaler wore them away.
float3 furTipMotion(FurCorner c0,FurCorner c1,FurCorner c2,FurCorner c,float3 p){
 [branch]if(furMotion==0)return 0;
 float3 e1=c1.p-c0.p,e2=c2.p-c0.p,n=cross(e1,e2);
 float3 f1=e1+c1.dp-c0.dp,f2=e2+c2.dp-c0.dp,m=cross(f1,f2);
 if(min(dot(n,n),dot(m,m))<=1e-20)return c.dp;
 float3 t=normalize(e1),s=normalize(f1);n=normalize(n);m=normalize(m);
 float3 o=p-c.p;
 return c.dp+dot(o,t)*s+dot(o,cross(n,t))*cross(m,s)+dot(o,n)*m-o;
}
// Colour plus the object motion and the depth it was written at (the motion
// PS variants; nativeMotionPS's rule). keep 0 leaves both targets as they
// were (blend by the output alpha). Strands write depth -1: they write no
// world depth, so the camera pass takes their motion wherever it is kept.
// ambient (slot 3, blended as the colour): the light ambient occlusion may
// take from the pixel. Fur left there what lies behind it, and occlusion took
// the grass's or the skin's light from the fur: dark purple and blue edges.
static float3 furAmbient=0;
struct FurPixel{float4 color:SV_Target0;float4 motion:SV_Target1;float4 depth:SV_Target2;float4 ambient:SV_Target3;};
FurPixel furMotionPixel(float4 color,float4 p,float4 objectClip,float4 cameraClip,float depth,float keep){
 FurPixel o=(FurPixel)0;o.color=color;o.ambient=float4(furAmbient,color.a);
 float2 size=nativeMotionJitter.zw;
 float2 pixel=p.xy-nativeMotionJitter.xy;
 float2 objectPixel=float2(objectClip.x/max(objectClip.w,1e-6)*.5+.5,.5-objectClip.y/max(objectClip.w,1e-6)*.5)*size;
 float2 cameraPixel=float2(cameraClip.x/max(cameraClip.w,1e-6)*.5+.5,.5-cameraClip.y/max(cameraClip.w,1e-6)*.5)*size;
 float2 motion=length(objectPixel-cameraPixel)>.1*size.x?cameraPixel-pixel:objectPixel-pixel;
 float written=cameraClip.w>1e-6&&objectClip.w>1e-6&&keep>0?1:0;
 o.motion=float4(motion,0,written);o.depth=float4(depth,0,0,written);
 return o;
}
// The record's fog, as the native colour pass applies it to figures: the
// atmosphere, then the stock fog factor with the depth fog to the border fog
// colour (cave fog light), then the draw-distance fade (nativePS's order).
float3 furFog(float3 c,float4 p,float3 wp){
 [branch]if(furDebug!=0){furAmbient=0;return float3(0,1,0);}   // F10 fur_debug 4: every fur fragment green
 [branch]if(furFogEnable==0)return c;
 float3 caveFog=nativeCaveFogLight(wp)+nativeCaveExitGlow(wp);
 float f=nativeFogFactor(furFogColor.w,p);furAmbient*=f;
 nativeAtmosphereCoreAt(c,p,saturate(furFogColor.rgb+caveFog),wp);
 c=lerp(saturate(borderFogColorAt(wp,furFogColor.rgb)+caveFog),c,f);
 nativeDrawFadeToAt(c,wp,furFogColor.rgb);
 return c;
}
)" R"(
// Coat direction on the surface: toward the tail and down the flanks (rest pose).
float3 furComb(float3 n,float3 forward){
 float3 c=-forward*.7+float3(0,0,-.6);
 c-=n*dot(c,n);
 return dot(c,c)>1e-8?normalize(c):float3(0,0,0);
}
// The growth direction: the surface normal blended with the direction away
// from the creature's tail-to-head axis. That field is continuous over the
// rest pose, so fur on two touching parts leans the same way and covers the
// join instead of following each part's own surface frame.
float3 furGrowth(float3 p,float3 n,FurFrame f){
 float3 tail=f.tail,axis=f.head-tail;float span=length(axis);
 if(span<1e-5)return n;axis/=span;
 float3 radial=p-(tail+axis*clamp(dot(p-tail,axis),0,span));
 if(dot(radial,radial)<1e-10)return n;
 return normalize(n*.55+normalize(radial)*.45);
}
float3 furWind(float3 p){
 float2 d=nativeWeatherWind.direction;float force=saturate(nativeWeatherWind.force);float t=furSeconds();
 float phase=dot(p,float3(1.7,1.3,.9))*2.3;
 return float3(d,0)*(.2+.6*force)*(.55+.45*sin(t*2.3+phase))+float3(-d.y,d.x,0)*.15*sin(t*3.1+phase*1.7);
}
#ifdef EID3D12
// D3D12: x is the texture's bindless index (NATIVE_SAMPLE's rule).
float4 furTexel(uint2 reference,float2 uv){
 Texture2D t=ResourceDescriptorHeap[NonUniformResourceIndex(nativeBindlessIndex(reference.x))];return t.Sample(furSampler,uv);
}
#else
float4 furTexel(uint2 reference,float2 uv){
 return reference.y!=0?nativeTextureArray.Sample(furSampler,float3(uv,reference.x)):nativeTexture.Sample(furSampler,uv);
}
#endif
// Sun, shadow, point and cave light of a fur fragment (the critter rule).
// The sun shadow is the surface's under the fur: tested at the root on the
// mesh with the mesh's tangent plane as receiver plane, so fur takes exactly
// the shadow of the skin it grows from. The fragment's own screen
// derivatives gave the plane of a camera-facing ribbon or a wind-moved
// shell, and strands at their own points dipped in and out of the hair
// mesh's own caster: flickering shadow on hair and fur.
float3 furLight(float3 albedo,float3 wp,float3 n,float facing,float2 pixel,float3 root,float3 rootNormal,out float visibility){
 visibility=1;
 [branch]if(shadowControl.x!=0||shadowBias[4].z>.5){
  float3 sn=dot(rootNormal,rootNormal)>1e-12?normalize(rootNormal):float3(0,0,1);
  float3 t=normalize(cross(sn,abs(sn.z)<.9?float3(0,0,1):float3(1,0,0))),b=cross(sn,t);
  visibility=saturate(nativeShadowVisibility(root+sn*.02,t*.01,b*.01,pixel,false));
 }
 // World hair receives the same sun/cloud visibility as the native material
 // pass. Cloud transmittance attenuates direct light only: the ambient and
 // lamps still light the coat. Use the root, like the geometric shadow, and
 // never sample the world's cloud field at interface-preview coordinates.
 [branch]if(furKind==1&&furInterface==0)visibility=min(visibility,skyCloudVisibility(root));
 float3 local=0;
 uint2 range=nativePointLightRange(wp);
 [loop]for(uint k=range.x;k<range.y;++k){
  NativePointLight light=nativePointLights[nativePointLightGrid[k]];
  float3 delta=light.centerInverseRadiusSquared.xyz-wp;float d2=dot(delta,delta);
  float reach=1-d2*light.centerInverseRadiusSquared.w;if(reach<=0)continue;
  float f=saturate(dot(n,delta*rsqrt(max(d2,1e-12)))*.5+.5);
  local+=light.color.rgb*(reach*reach*f*(light.color.w>0?.65:1));
 }
 local+=nativeCaveBounce(wp,n);
 // The record's emissive as calculateWorldLighting adds it: highlighted
 // units glow through their fur and hair like their mesh.
 float3 sunLight=nativeWorldSunDiffuse.rgb*facing*visibility;
 float3 light=saturate(max(nativeWorldAmbient.rgb,sunLight)+local+furEmissive.rgb);
 furAmbient=albedo*max(light-saturate(sunLight+local+furEmissive.rgb),0);
 return albedo*light;
}
float3 furSun(){return dot(nativeWorldSunDirection.xyz,nativeWorldSunDirection.xyz)>1e-12?normalize(nativeWorldSunDirection.xyz):float3(0,0,1);}
// Root dark, tips a little light: the coat's own colour stays (stripes kept).
float3 furShade(float3 albedo,float h){return albedo*lerp(.82,1.08,h);}
float furHeadRadius(){
 if(furHeadNode==0xffffffffu||furHeadSphere.w<=0)return 0;
 float4x4 m=nativeNodeMatrix(furPoseBase+furHeadNode);
 return furHeadSphere.w*length(float3(m[0][0],m[1][0],m[2][0]));
}
// Level of detail from screen size: the head (hair) or the creature (coat)
// radius in pixels, 0 at furLodMin, 1 at furLodFull. Every stage of a draw
// computes the same value from the same per-draw inputs.
float furPixelsOf(row_major float4x4 clip,bool hair){
 float3 centre;float radius;
 if(hair){
  float4x4 m=nativeNodeMatrix(furPoseBase+furHeadNode);
  centre=mul(m,float4(furHeadSphere.xyz,1)).xyz;radius=furHeadRadius();
 }else{
  // The root node: between head and tail, a swinging tail moved it.
  centre=furNodePosition(furPoseBase);
  radius=furBodyRadius;
 }
 float4 c=mul(clip,float4(centre,1));
 if(c.w<=1e-4)return 0;
 float3 view=liquidViewDirection(clip,centre);
 float3 side=cross(view,float3(0,0,1));side=dot(side,side)>1e-8?normalize(side):float3(1,0,0);
 float4 e=mul(clip,float4(centre+side*radius,1));
 return length((e.xy/e.w-c.xy/c.w)*.5*furViewport);
}
float furPixels(row_major float4x4 clip){return furPixelsOf(clip,furKind==1);}
float furLod(row_major float4x4 clip){return saturate((furPixels(clip)-furLodMin)/max(furLodFull-furLodMin,1));}
// Strand count factor (fewer far away, fading to none at furLodMin) and the
// width that keeps the cover with fewer strands.
float furStrandFactor(float lod){return lerp(.2,1,lod*sqrt(lod))*smoothstep(0,.1,lod);}
// Sub-pixel strands: a strand narrower than ~0.6 px is drawn one pixel wide
// with its coverage as alpha anyway, so fewer of them (to a quarter), each
// proportionally wider, give the same cover for less overdraw. The world
// width is the strand's base width; the scale is pixels per world unit of
// the LOD's measure (head or creature radius).
float furThinOf(float worldWidth,float px,bool hair){
 float r=hair?furHeadRadius():furBodyRadius;
 return r>0?clamp(worldWidth*px/r/.6,.25,1):1;
}
float furThin(float worldWidth,float px){return furThinOf(worldWidth,px,furKind==1);}
uint furLodSegments(float lod){return max(2u,(uint)round(furSegments*lerp(.5,1,lod)));}
)" R"(
// A hair triangle's record (FurProfile::hair_border, after the nodes, three
// elements a triangle; hair model v4): the mesh's bend under its
// strands forward and backward along their direction (bend.xy), how far they
// may reach ahead from each of the triangle's corners (bend.zw, reach.x) and
// behind (reach.yzw) in units of sqrt(area), the undercoat's depth under each
// corner in head radii (extra.xyz) and flags (extra.w: 1 the texture axis is
// V, 2 an underside left open, 4 an underside). Without one: no bend, no end.
void furHairRecord(uint node,uint tri,out float4 bend,out float4 reach,out float4 extra){
 float start=node<furNodeCount?furNodes[furNodeOffset+node].z:-1;
 bend=float4(0,0,1e9,1e9);reach=1e9;extra=float4(.03,.03,.03,furHairAxis);
 [branch]if(start>=0){uint at=furNodeOffset+furNodeCount+(uint)start+3*tri;bend=furNodes[at];reach=furNodes[at+1];extra=furNodes[at+2];}
}
// Hair grows only on triangles its mesh draws: the record's cull mode on
// the triangle's winding in this clip space. Strands and the undercoat on
// culled back faces showed hair the mesh never shows (above helmets, the
// inside of trimmed caps) and the undercoat there covered strands dark
// (r4 run, 6f300ba0: black patches = undercoat). The sign is the runtime's,
// not derived: the textbook mapping (NDC counter-clockwise = screen
// clockwise, drawn under D3DCULL_CCW) grew hair on exactly the culled faces
// (r5 run, 5771ad7f: Karansul's inner cap, 2285's cap above its helmet),
// so these corners reach the rasteriser in the opposite order.
bool furHairFaceDrawn(row_major float4x4 clip,FurCorner c0,FurCorner c1,FurCorner c2){
 if(furCullMode!=2&&furCullMode!=3)return true;
 float4 a=mul(clip,float4(c0.p,1)),b=mul(clip,float4(c1.p,1)),c=mul(clip,float4(c2.p,1));
 if(min(a.w,min(b.w,c.w))<=1e-5)return true;
 float2 e1=b.xy/b.w-a.xy/a.w,e2=c.xy/c.w-a.xy/a.w;
 float ccw=e1.x*e2.y-e1.y*e2.x;   // > 0: counter-clockwise in NDC
 return furCullMode==3?ccw<0:ccw>0;
}
// A hair triangle's strand direction: the surface tangent of its painted
// texture axis (dP/du or dP/dv; its length is world units per UV unit). The
// axis is the triangle's own (its record's flags): a texture piece painted
// turned takes the other one (v4, fur_hair_records).
bool furHairTangent(FurCorner c0,FurCorner c1,FurCorner c2,uint axis,out float3 tangent){
 float3 e1=c1.p-c0.p,e2=c2.p-c0.p;float2 d1=c1.uv-c0.uv,d2=c2.uv-c0.uv;
 float det=d1.x*d2.y-d2.x*d1.y;tangent=0;
 if(abs(det)>=1e-12)tangent=axis==0?(e1*d2.y-e2*d1.y)/det:(e2*d1.x-e1*d2.x)/det;
 if(dot(tangent,tangent)>1e-16)return true;
 // A face whose texture coordinates collapse to a line or a point (hair
 // meshes map hems and inner layers onto one texel strip) has no painted
 // direction: its strands fall down the surface (world z is up), or along
 // an edge on a level face. The tangent is made very long so a strand's
 // texture position stays put (furStrandVS steps uv by length / |tangent|).
 // They grew no strands at all, and the dark undercoat showed through
 // (save "hair flicker", Babur: strand-less face view, 2026-11-01).
 float3 n=cross(e1,e2);n=dot(n,n)>1e-20?normalize(n):float3(0,0,1);
 float3 down=float3(0,0,-1)-n*(-n.z);
 if(dot(down,down)<.01)down=e1-n*dot(e1,n);
 if(dot(down,down)<1e-16)return false;
 tangent=normalize(down)*1e4;
 return true;
}

// ------------------------------------------------------------------ shells
struct FurShellOut{float4 p:SV_Position;float2 uv:TEXCOORD0;nointerpolation uint2 reference:TEXCOORD1;float3 wp:TEXCOORD2;
 float3 n:TEXCOORD3;float h:TEXCOORD4;float len:TEXCOORD5;
 float4 objectClip:TEXCOORD6;float4 cameraClip:TEXCOORD7;float3 root:TEXCOORD8;};
FurShellOut furShellVS(uint vid:SV_VertexID,uint shell:SV_InstanceID){
 FurShellOut o=(FurShellOut)0;o.p=float4(0,0,-1,1);
 uint tri=vid/3,corner=vid%3;
 NativeInstance instance=loadNativeInstance(furInstance);
 if(tri>=furTriangles||!furWorldCurrent(instance))return o;
 furTrailSink=furVertexTrailSink(instance);
 FurFrame frame=furTriangleFrame(tri);
 FurCorner c0=furLoadCorner(tri,0,frame),c1=furLoadCorner(tri,1,frame),c2=furLoadCorner(tri,2,frame);
 if(max(c0.len,max(c1.len,c2.len))<=0)return o;   // the whole triangle grows nothing
 if(c0.role>5.5)return o;                          // fur armour grows strands only
 if(!furCoatTriangle(c0,c1,c2))return o;           // no coat on horn
 FurCorner c=c2;if(corner==0)c=c0;else if(corner==1)c=c1;
 float lod=furLod(instance.objectToClip);
 [branch]if(furKind==1){
  // Hair undercoat (v4): the hair mesh under its surface by each
  // corner's depth (its record: 3% of the head radius, less where another
  // layer of hair lies close behind, so the layers never swap), solid and
  // dark, drawn on both sides: a face seen from behind is the hair's inside
  // (open at the face, the nape and the cut undersides), in the hair's
  // shaded colour, so the background never shows through it. Far away,
  // where the strands thin out, it takes the hair's full colour (the mesh's
  // own look) so the hair never goes dark.
  float4 record,reach,extra;furHairRecord(c0.node,tri,record,reach,extra);
  uint flags=(uint)extra.w;
  if((flags&2u)!=0)return o;   // an underside with hair straight behind it: left open
  bool drawn=furHairFaceDrawn(instance.objectToClip,c0,c1,c2);
  if(furDepthHull!=0&&!drawn)return o;   // the depth hull is the hair's outside only
  // Interface close-ups (portraits): just under the mesh, as their strands lie
  // on it; deeper put it under the scalp where the hair mesh sits close.
  float depth=corner==0?extra.x:corner==1?extra.y:extra.z;
  float3 q=c.p+c.n*furHeadRadius()*(furDepthHull!=0?.004:furInterface!=0?-.003:-depth);
  o.p=mul(instance.objectToClip,float4(q,1));
  // An underside is one flat colour: its texture's streaks run across it and
  // read as a striped slab.
  o.uv=(flags&4u)!=0?(c0.uv+c1.uv+c2.uv)/3:c.uv;
  o.reference=instance.nativePadding.xy;o.wp=q;o.root=c.p;o.n=drawn?c.n:-c.n;o.h=drawn?lerp(1,.3,smoothstep(.3,.9,lod)):.3;o.len=1;
  furMotionClips(q,c.dp,o.objectClip,o.cameraClip);
  return o;
 }
 // Fewer shells as the creature shrinks on screen; none below half the
 // no-strand size (fur too small to see).
 uint shells=furPixels(instance.objectToClip)<furLodMin*.5?0u:(uint)ceil(furShells*lerp(.3,1,lod));
 if(shell>=shells)return o;
 float h=(shell+1.0)/shells;
 float3 restP=furRestPoint(frame,c.p),restN=furRestDirection(frame,c.n);
 float3 bend=mul(frame.turn,furComb(restN,frame.forward))*.55+furWind(restP)*.15;
 float3 p=c.p+mul(frame.turn,furGrowth(restP,restN,frame))*c.len*h*.85+bend*c.len*h*h;
 o.p=mul(instance.objectToClip,float4(p,1));
 o.uv=c.uv;o.reference=instance.nativePadding.xy;o.wp=p;o.root=c.p;o.n=c.n;o.h=h;o.len=c.len;
 furMotionClips(p,furTipMotion(c0,c1,c2,c,p),o.objectClip,o.cameraClip);
 return o;
}
float4 furShellColor(FurShellOut i){
 if(i.len<=1e-5)return float4(0,0,0,-1);   // discarded by the entry (FXC loses a value read after an inlined discard)
 [branch]if(furKind==1){
  // Hair undercoat: the hair's own colour, deep in shadow (the strands carry the light).
  float3 n=normalize(i.n);float visibility;
  return float4(furFog(furLight(furTexel(i.reference,i.uv).rgb*i.h,i.wp,n,saturate(dot(n,furSun())*.5+.5),i.p.xy,i.root,n,visibility),i.p,i.wp),1);
 }
 // Strands at hashed positions (the nearest of the 3x3 neighbouring cells'
 // jittered points), each with its own length and thickness: no grid.
 float2 cell=i.uv*furDensity;float2 id=floor(cell),f=frac(cell);
 float best=2;
 [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
  float2 o=float2(x,y),c=id+o;
  float2 j=float2(furHash2(c),furHash2(c+31.7));
  float tip=.4+.6*furHash2(c+7.1);
  float radius=(.45+.35*furHash2(c+3.3))*(1-i.h/tip)+.04;
  if(i.h<tip)best=min(best,length(o+j-f)/radius);
 }
 if(best>1)return float4(0,0,0,-1);
 float3 albedo=furShade(furTexel(i.reference,i.uv).rgb,i.h);
 float3 n=normalize(i.n);float3 sun=furSun();
 float facing=saturate(dot(n,sun)*.5+.5);   // soft wrap: fur scatters light
 float visibility;
 return float4(furFog(furLight(albedo,i.wp,n,facing,i.p.xy,i.root,n,visibility),i.p,i.wp),1);
}

)" R"(
// -------------------------------------------------------------------- fins
// Each triangle edge extrudes a fur quad as high as the shells, which fills
// the coat's outline between them. Rejected: fins growing from nothing to 1.5
// times the coat where the triangle turned edge-on: on a swinging tail long
// spikes burst out of the outline and went back (user, 2026-12-30).
struct FurFinOut{float4 p:SV_Position;float2 uv:TEXCOORD0;nointerpolation uint2 reference:TEXCOORD1;float3 wp:TEXCOORD2;
 float3 n:TEXCOORD3;float h:TEXCOORD4;float stripe:TEXCOORD5;
 float4 objectClip:TEXCOORD6;float4 cameraClip:TEXCOORD7;float3 root:TEXCOORD8;};
FurFinOut furFinVS(uint vid:SV_VertexID,uint tri:SV_InstanceID){
 FurFinOut o=(FurFinOut)0;o.p=float4(0,0,-1,1);
 NativeInstance instance=loadNativeInstance(furInstance);
 if(tri>=furTriangles||!furWorldCurrent(instance))return o;
 furTrailSink=furVertexTrailSink(instance);
 FurFrame frame=furTriangleFrame(tri);
 FurCorner c0=furLoadCorner(tri,0,frame),c1=furLoadCorner(tri,1,frame),c2=furLoadCorner(tri,2,frame);
 if(max(c0.len,max(c1.len,c2.len))<=0||c0.role>5.5)return o;   // fur armour: strands only
 if(!furCoatTriangle(c0,c1,c2))return o;   // no coat on horn
 float grow=smoothstep(.5,1,furPixels(instance.objectToClip)/max(furLodMin,1));   // with distance only
 if(grow<=0)return o;
 uint edge=vid/6,k=vid%6;
 FurCorner a=c2,b=c0;
 if(edge==0){a=c0;b=c1;}else if(edge==1){a=c1;b=c2;}
 bool atB=(k==1||k==4||k==5),top=(k==2||k==3||k==5);
 FurCorner c=a;if(atB)c=b;
 float len=c.len*grow;
 float3 p=c.p;
 if(top){
  float3 restP=furRestPoint(frame,c.p),restN=furRestDirection(frame,c.n);
  p+=mul(frame.turn,furGrowth(restP,restN,frame)*.8+furComb(restN,frame.forward)*.5)*len+furWind(restP)*len*.15;
 }
 float spacing=max(max(a.len,b.len)*.18,1e-4);
 o.p=mul(instance.objectToClip,float4(p,1));
 o.uv=c.uv;o.reference=instance.nativePadding.xy;o.wp=p;o.root=c.p;o.n=c.n;o.h=top?1:0;
 furMotionClips(p,furTipMotion(c0,c1,c2,c,p),o.objectClip,o.cameraClip);
 o.stripe=(atB?length(b.p-a.p):0)/spacing+furHash(tri*3u+edge)*17;
 return o;
}
float4 furFinColor(FurFinOut i){
 float id=floor(i.stripe);float f=frac(i.stripe)-.5;
 float j=(furHash2(float2(id,3.1))-.5)*.5;
 float tip=.45+.55*furHash2(float2(id,9.7));
 if(i.h>=tip)return float4(0,0,0,-1);
 float width=(.25+.2*furHash2(float2(id,5.3)))*(1-i.h/tip)+.03;
 if(abs(f-j)>width)return float4(0,0,0,-1);
 float3 albedo=furShade(furTexel(i.reference,i.uv).rgb,i.h);
 float3 n=normalize(i.n);float3 sun=furSun();
 float facing=saturate(dot(n,sun)*.5+.5);
 float visibility;
 return float4(furFog(furLight(albedo,i.wp,n,facing,i.p.xy,i.root,n,visibility),i.p,i.wp),1);
}

)" R"(
// ----------------------------------------------------------------- strands
// Counts each furry triangle's strands (furStrandCountCS, one thread per
// triangle) into the draw's triangle slots (nativeTriangleOutput, u0);
// furStrandOrderCS then adds to each slot the strands of the triangles
// before it and stores the draw's instance count (nativeIndirectArgs, u1).
// A strand instance finds its triangle in those sums (furStrandOf): strand
// k of triangle t is instance before(t)+k, the triangle order. The strands
// blend without depth writes, so their order is the composite: a list filled
// in atomic arrival order changed every frame and overlapping strands
// flickered on a still frame (opaque-strand probe on save "fur flicker": the
// fur's frame-to-frame changes vanished). Only strand draws run it.
// One slot a triangle: the order pass used to write every strand's
// (triangle, strand) pair into a list that held furStrandsPerTriangle slots
// for every triangle in view, 3 to 4 KiB a triangle, hundreds of MiB with a
// crowd of furred units, grown in play.
uint furCountSlot(uint tri){return furListBase+tri;}
uint furStrandCount(uint tri,NativeInstance instance,out float back);
[numthreads(64,1,1)]void furStrandCountCS(uint3 id:SV_DispatchThreadID){
 uint tri=id.x;
 NativeInstance instance=loadNativeInstance(furInstance);
 if(furStrandsPerTriangle==0||tri>=furTriangles)return;
 // The draw's strip length for this LOD (every draw's thread 0).
 if(tri==0){float lod=saturate((furPixels(instance.objectToClip)-furLodMin)/max(furLodFull-furLodMin,1));
  nativeIndirectArgs.Store(furArgsOffset,2*(furLodSegments(lod)+1));}
 // .z: how far the triangle's face is turned away (hair, v4: its inner strands' share; furStrandVS)
 float back;uint n=furStrandCount(tri,instance,back);
 nativeTriangleOutput[furCountSlot(tri)]=uint4(n,0,asuint(back),0);
}
// One dispatch for the frame's strand draws, a group per draw: its list
// base, triangles, slots and argument offset from the order table (uint4 in
// the node buffer at furOrderBase).
groupshared uint furScan[256];
[numthreads(256,1,1)]void furStrandOrderCS(uint3 id:SV_GroupThreadID,uint3 group:SV_GroupID){
 uint4 draw=asuint(furNodes[furOrderBase+group.x]);
 uint triangles=draw.y,counts=draw.x,argsOffset=draw.w;
 uint lane=id.x,running=0;
 for(uint first=0;first<triangles;first+=256){
  uint tri=first+lane;
  uint4 slot=tri<triangles?nativeTriangleOutput[counts+tri]:0;uint n=slot.x;
  furScan[lane]=n;GroupMemoryBarrierWithGroupSync();
  [unroll]for(uint step=1;step<256;step<<=1){
   uint add=lane>=step?furScan[lane-step]:0;GroupMemoryBarrierWithGroupSync();
   furScan[lane]+=add;GroupMemoryBarrierWithGroupSync();
  }
  uint base=running+furScan[lane]-n;   // exclusive prefix: triangle order
  if(tri<triangles)nativeTriangleOutput[counts+tri]=uint4(n,base,slot.z,0);
  running+=furScan[255];GroupMemoryBarrierWithGroupSync();
 }
 if(lane==0)nativeIndirectArgs.Store(argsOffset+4,running);
}
uint furStrandCount(uint tri,NativeInstance instance,out float back){
 back=0;
 if(!furWorldCurrent(instance))return 0;
 FurFrame frame=furTriangleFrame(tri);
 FurCorner c0=furLoadCorner(tri,0,frame),c1=furLoadCorner(tri,1,frame),c2=furLoadCorner(tri,2,frame);
 float area=.5*length(cross(c1.p-c0.p,c2.p-c0.p));
 // A triangle whose strands cannot reach the view grows none: its sphere
 // (centre, farthest corner) grown by its longest strand, against the
 // view's six planes. The units are culled whole (their bounds), but one
 // with the camera inside them counted every strand: at the leader's head
 // (camera hero, zoom 2) a head a few centimetres from the eye drew 1.3 ms
 // (a69) and 2.6 ms (v4) of strands for a bow tip on screen (laptop job
 // 208).
 {
  float3 centre=(c0.p+c1.p+c2.p)/3;
  float reach=max(length(c0.p-centre),max(length(c1.p-centre),length(c2.p-centre)))+
   (furKind==1?2.5*sqrt(area)*furLengthScale:2*max(c0.len,max(c1.len,c2.len)));
  row_major float4x4 m=instance.objectToClip;
  float4 x=m[0],y=m[1],z=m[2],w=m[3];
  float4 planes[6]={w+x,w-x,w+y,w-y,z,w-z};
  [unroll]for(uint k=0;k<6;++k)
   if(dot(planes[k].xyz,centre)+planes[k].w<-reach*length(planes[k].xyz))return 0;
 }
 float wanted;
 if(furKind==1){
  // Hair: strands about 1.6x the triangle's size, enough ribbons to cover it
  // furDensity times over.
  float3 tangent;float radius=furHeadRadius();
  float4 record,reach,extra;furHairRecord(c0.node,tri,record,reach,extra);
  if(abs(c0.role-5)>.5||radius<=0||!furHairTangent(c0,c1,c2,(uint)extra.w&1u,tangent))return 0;
  // Faces just past the outline keep their strands: dropping them as their
  // face turned past edge-on made the edge strands pop in and out with the
  // view angle (user, Karansul, tip probe 2026-11-13). Their strands bend
  // with the mesh (furStrandVS), along the outline, not over it. Faces
  // turned clearly away (inner caps, above helmets) still grow none.
  // Rejected: every face whose drawn side looks out from the head
  // (efc901aa): with straight strands that made the spikes past the outline
  // permanent.
  // A face just past edge-on fades its strands out as it turns away (v4,
  // #369; the slot keeps how far, .z, for furStrandVS): kept whole to 0.3
  // they popped out there. Rejected (laptop job 208): strands on the
  // inner side of faces seen from behind, both sets while they turned:
  // +1.29 ms of strands in the close view on a 3070.
  if(!furHairFaceDrawn(instance.objectToClip,c0,c1,c2)){
   float3 fn=cross(c1.p-c0.p,c2.p-c0.p);
   if(dot(fn,fn)<=1e-20)return 0;
   back=smoothstep(.1,.3,abs(dot(normalize(fn),liquidViewDirection(instance.objectToClip,(c0.p+c1.p+c2.p)/3))));
   if(back>=1)return 0;
  }
  wanted=area*furDensity/(1.6*sqrt(area)*furWidth*radius);
 }else{
  if(max(c0.len,max(c1.len,c2.len))<=0||abs(c0.role-5)<.5)return 0;
  if(c0.role>5.5&&!furStrandTriangle(c0.uv,c1.uv,c2.uv))return 0;   // fur armour: triangles wholly on fur (furStrandVS)
  if(!furCoatTriangle(c0,c1,c2))return 0;   // creature coats: none on horn
  // The same count from every side: raised at grazing angles, strands came
  // and went as an animated part turned to the camera (creatures take shells;
  // these are fur armour's).
  wanted=area*furDensity*1.1;
 }
 float px=furPixels(instance.objectToClip);float lod=saturate((px-furLodMin)/max(furLodFull-furLodMin,1));
 wanted*=furStrandFactor(lod)*furThin(furKind==1?furWidth*furHeadRadius():furWidth*c0.len,px);
 uint n=(uint)wanted;if(furHash(tri*7919u+furInstance*31u)<frac(wanted))n++;
 return min(n,furStrandsPerTriangle);
}
)" R"(
struct FurStrandOut{float4 p:SV_Position;float2 uv:TEXCOORD0;nointerpolation uint2 reference:TEXCOORD1;float3 wp:TEXCOORD2;
 float3 tangent:TEXCOORD3;float3 n:TEXCOORD4;float3 view:TEXCOORD5;float t:TEXCOORD6;float alpha:TEXCOORD7;float tint:TEXCOORD8;
 float4 objectClip:TEXCOORD9;float4 cameraClip:TEXCOORD10;float3 root:TEXCOORD11;
 nointerpolation float2 shadowSeed:TEXCOORD12;};   // the strand's shadow filter rotation seed (furStrandColor)
// The ribbon vertex of a strand point: camera facing, widened to one pixel
// when thinner (the coverage goes to alpha).
void furRibbon(inout FurStrandOut o,row_major float4x4 clip,float3 p,float3 dp,float3 dir,float3 n,float width,float t,float side,float fade){
 float3 tangent=dot(dir,dir)>1e-12?normalize(dir):n;
 float3 view=liquidViewDirection(clip,p);
 float3 across=cross(tangent,view);
 across=dot(across,across)>1e-12?normalize(across):float3(1,0,0);
 float4 c=mul(clip,float4(p,1)),e=mul(clip,float4(p+across*width,1));
 float coverage=1;
 if(c.w>1e-5&&e.w>1e-5){
  float pixels=length((e.xy/e.w-c.xy/c.w)*.5*furViewport);
  if(pixels<1){width/=max(pixels,1e-3);coverage=max(pixels,.05);}
 }
 float3 q=p+across*width*.5*side;
 o.p=mul(clip,float4(q,1));
 furMotionClips(q,dp,o.objectClip,o.cameraClip);
 o.wp=p;o.tangent=tangent;o.n=n;o.view=view;o.t=t;
 o.alpha=coverage*fade;
}
// Strands draw as one triangle strip per instance: vertex 2k and 2k+1 are
// point k's two ribbon sides.
void furStrandCorner(uint vid,out float t,out float side){
 side=(vid&1u)!=0?1:-1;
 t=(float)(vid>>1)/furSegments;
}
// The triangle and strand of a strand instance: the last triangle whose
// strands-before count is not above the instance (the triangles without
// strands share the count of the next one that has some, and lose to it).
bool furStrandOf(uint iid,out uint tri,out uint strand,out uint4 slot){
 tri=strand=0;slot=0;if(furTriangles==0)return false;
 uint low=0,high=furTriangles-1;
 [loop]for(uint step=0;step<24&&low<high;++step){
  uint middle=(low+high+1)>>1;
  if(furStrandList[furListBase+middle].y<=iid)low=middle;else high=middle-1;
 }
 slot=furStrandList[furListBase+low];
 tri=low;strand=iid-slot.y;
 return iid>=slot.y&&strand<slot.x;
}
)" R"(
// Compiled once per kind (FUR_HAIR_STRANDS: hair; without: creature coats
// and fur armour): as one shader with a branch on furKind it carried both
// paths (1389 slots, 31 temps with hair model v4, against the 1290/29 gate).
#ifdef FUR_HAIR_STRANDS
#define FUR_STRAND_HAIR true
#else
#define FUR_STRAND_HAIR false
#endif
FurStrandOut furStrandVS(uint vid:SV_VertexID,uint iid:SV_InstanceID){
 FurStrandOut o=(FurStrandOut)0;o.p=float4(0,0,-1,1);
 uint tri,strand;uint4 slot;if(!furStrandOf(iid,tri,strand,slot))return o;
 // The draw's own clip: persistent records (instance bit 31) take the frame's
 // world clip (loadNativeInstance); an interface record (portrait, panel
 // doll, outfit screen) its own, never the world camera's.
 NativeInstance instance=loadNativeInstance(furInstance);
 row_major float4x4 clip=instance.objectToClip;
 furTrailSink=furVertexTrailSink(instance);
 FurFrame frame=furTriangleFrame(tri);
 FurCorner c0=furLoadCorner(tri,0,frame),c1=furLoadCorner(tri,1,frame),c2=furLoadCorner(tri,2,frame);
 // A face turning away fades its strands out (v4): how far, from the
 // count pass (its slot's .z; furStrandCount).
 float setWeight=FUR_STRAND_HAIR?1-asfloat(slot.z):1;
 uint seed=tri*7919u+strand*104729u+furInstance*31u;
 float a=furHash(seed+1u),b=furHash(seed+2u);if(a+b>1){a=1-a;b=1-b;}
 float3 root=c0.p+(c1.p-c0.p)*a+(c2.p-c0.p)*b;
 float3 n=normalize(c0.n+(c1.n-c0.n)*a+(c2.n-c0.n)*b);
 float2 uv=c0.uv+(c1.uv-c0.uv)*a+(c2.uv-c0.uv)*b;
 float rootLength=c0.len+(c1.len-c0.len)*a+(c2.len-c0.len)*b;
 float3 rootDp=c0.dp+(c1.dp-c0.dp)*a+(c2.dp-c0.dp)*b;
 o.root=root;o.shadowSeed=float2(seed&1023u,(seed>>10)&1023u);
 float px=furPixelsOf(clip,FUR_STRAND_HAIR);float lod=saturate((px-furLodMin)/max(furLodFull-furLodMin,1));
 float t,side;furStrandCorner(vid,t,side);
 t*=(float)furSegments/furLodSegments(lod);
 float widen=min(rsqrt(max(lerp(.2,1,lod*sqrt(lod)),1e-3)),2.5)/
             furThinOf(FUR_STRAND_HAIR?furWidth*furHeadRadius():furWidth*c0.len,px,FUR_STRAND_HAIR);
 [branch]if(FUR_STRAND_HAIR){
  // Hair: a thin strand lying on the hair mesh along its painted direction,
  // centred on the root and bent with the mesh along it, so it follows
  // locks and curls.
  float3 tangentUv;float radius=furHeadRadius();
  float4 record,reach,extra;furHairRecord(c0.node,tri,record,reach,extra);
  uint axis=(uint)extra.w&1u;
  if(!furHairTangent(c0,c1,c2,axis,tangentUv)||radius<=0)return o;
  // A face without a painted direction (collapsed texture coordinates,
  // furHairTangent's very long fallback) hangs its strands from the root:
  // down along the surface, or straight down where the face looks down (a
  // hem's underside). Centred strands along an edge direction ran sideways
  // and up there (fur_tip_probe run: every flared tip was on those faces);
  // straight down everywhere left the sloped faces bare.
  // Exactly the direction fur_hair_border walked to bend and end them: its
  // part's own down (the posed node's -Z) along the triangle's plane, and
  // no clump turn. World down along each root's normal, turned up to
  // 10 degrees, left the measured path on Babur's nearly level hem lip, where
  // the down-slope swings far round with a small change, and those strands
  // ran on past the lip unended: a fan of tips at the back hem corner.
  bool hang=dot(tangentUv,tangentUv)>1e6;
  float4x4 m=nativeNodeMatrix(furPoseBase+c0.node);float3 z=float3(m[0][2],m[1][2],m[2][2]);
  float3 face=cross(c1.p-c0.p,c2.p-c0.p);
  // Where the root's vertex normal leans off its face (an edge whose normals
  // were averaged with a cap: hr.03's ponytail end), a painted direction is
  // laid in the face's plane: against that normal it left the face, and the
  // records' measure cut those strands to nothing (v4). Bend and depth keep
  // the vertex normal.
  float3 fnv=normalize(face);fnv=dot(fnv,n)<0?-fnv:fnv;
  float3 nT=normalize(lerp(n,fnv,1-smoothstep(.6,.82,dot(fnv,n))));
  float3 T=hang?face*(dot(z,face)/dot(face,face))-z:tangentUv-nT*dot(tangentUv,nT);
  if(dot(T,T)<1e-16)return o;
  float perUv=hang?1e4:length(T);T/=hang?length(T):perUv;
  float3 e1=c1.p-c0.p,e2=c2.p-c0.p;
  float area=.5*length(cross(e1,e2));
  // The bend is the mesh's own, measured once per hair mesh (fur_hair_border):
  // how far the mesh falls away from the root triangle's tangent plane a
  // strand's half length along its direction, each way, over the triangles
  // there. The normal's change across the root triangle alone missed the
  // folds past it (hem, crown, outline), and straight strands stood out over
  // them as spikes. Rejected: strands walked flat onto the mesh's
  // triangles (d30aa06f): blocky (user).
  // Clumps: strands of one triangle region share a direction jitter (turned
  // about the normal; none for hanging strands, above) and a brightness
  // offset.
  uint clump=tri*131u+strand/8u;
  float turn=hang?0:(furHash(clump*5u+21u)-.5)*.35;
  float3 Bn=cross(hang?n:nT,T);T=normalize(T*cos(turn)+Bn*sin(turn));
  // Loose strays, more toward the ends (downward faces): a little longer,
  // with the same wave and wind as every strand, lying on the hair.
  // Rejected (user, twice): strays lifting off the surface and 2.5x-long
  // strays; both stood out of the outline as spikes (fur_debug red, 78faeabb).
  float stray=furHash(seed+8u)<.08+.12*saturate(-n.z)?1:0;
  // Depth layer: from inside the mesh (just over the undercoat) up to its
  // surface, never beyond: the authored hair mesh is the hair's outside.
  // Strands up to 1.5% of the head radius above it pierced helmets fitted
  // close over the hr.XX.armorYY parts and lifted the hair's outline
  // (fur_debug 3 run, 97523671: the specks on helmets were that layer).
  // Deeper strands are darker (self-shadow).
  // Interface records (portrait, panel doll, outfit screen) are close-ups:
  // where the hair mesh lies within that layer of the scalp, the deeper
  // strands went under the head and the scalp showed through the hair
  // (3ppl portraits, run without cb718552's lift). Their strands lie on the
  // hair mesh itself, never above it (so never through a helmet over it);
  // this replaces that lift toward the eye, which put strands over helmets.
  float layer=furHash(seed+10u);
  float depth=furInterface!=0?0:lerp(-.025,0,layer)*radius;
  float len=1.6*sqrt(area)*(.8+.4*furHash(seed+4u))*furLengthScale*(1+.3*stray);
  // Strands end at the hair mesh's own extent: centred on its root, a strand
  // reached up to half its length past an open edge (a helmet part's
  // trimmed rim, a hairline, a lock's tip) and stood out through the helmet
  // or off the head. Each half ends where the mesh's walks from the
  // triangle's corners met one, interpolated at the root: the strands of
  // neighbouring triangles end on one continuous line, slanted with the rim.
  float size=sqrt(max(area,1e-20));
  float3 corners=float3(1-a-b,a,b)*size;   // the root's barycentric weights
  float ahead=clamp(dot(float3(record.zw,reach.x),corners),0,.5*len);
  float behind=clamp(dot(reach.yzw,corners),0,.5*len);
  // Hanging strands are centred too, bent and ended by their face's record
  // like any (fur_hair_border measures them down the surface): from the
  // root down, as long as a centred strand's half, unbent and clamped only
  // by the border distance, they left Babur's hem bare under a ragged line
  // of tips and stood out sideways at its corners.
  // v4: a strand's opacity belongs to its natural length (the root and tip
  // fades over -len/2..len/2), not to its drawn span: a strand the mesh cut
  // is as opaque as its uncut neighbours up to the cut, so the hair is as
  // dense at every mesh edge as in its middle. A cut end dissolves over its
  // own last stretch (a random length per strand) on the strand's end
  // segment; a strand cut down to a speck fades out (specks read as dots).
  float span=ahead+behind,speck=smoothstep(.015*radius,.04*radius,span);
  uint segs=furLodSegments(lod),k=vid>>1;
  float cutA=ahead<.5*len-1e-7?1:0,cutB=behind<.5*len-1e-7?1:0;
  float oA=cutA*.07*radius*(.3+.7*furHash(seed+12u)),oB=cutB*.07*radius*(.3+.7*furHash(seed+13u));
  float fit=min(1,.8*span/max(oA+oB,1e-9));oA*=fit;oB*=fit;
  if((float)segs-cutA-cutB<1){oA=oB=cutA=cutB=0;}
  float s=k==0?-behind:k>=segs?ahead:lerp(-behind+oB,ahead-oA,((float)k-cutB)/((float)segs-cutA-cutB));
  float tn=s/len+.5;
  float fade=smoothstep(0,.2,tn)*smoothstep(1,.6,tn)*((k==0&&cutB>0)||(k>=segs&&cutA>0)?0:1);
  float bend=(s<0?record.y:record.x)/size;
  float3 B=cross(n,T);
  // Every strand, strays included, follows the scalp's curvature along its
  // length: a stray drawn straight (tangent at its root, 2.5x longer) rose
  // off a curved scalp at both ends (user: spikes; fur_debug run, 49d4e4fc).
  // Strays wave and sway like every strand: their own wider wave (0.013 of
  // the head radius) and tip-weighted wind (0.09) crossed the flow, and at
  // the outline, where the surface is seen edge-on, that sideways push read
  // as strands sticking out at odd angles (user, tip probe blue strands).
  // The wave belongs to the place on the strand, not to the drawn span (v4).
  float3 p=root+T*s+n*(depth-.5*bend*s*s)+B*sin(tn*6.2831853+furHash(seed+7u)*6.2831853)*radius*.003;
  // Wind moves strands along the surface only, never off it (same reason).
  float3 wind=furWind(root);wind-=n*dot(wind,n);
  p+=wind*radius*.03;
  float3 dir=T-n*bend*s;
  // No body collision: the strands lie on the authored hair mesh, which
  // already rests on the body. Pushing points out of the body collision shapes swung
  // strands outward at the nape and shoulders (fur_debug run, 78faeabb).
  float2 along=axis==0?float2(1,0):float2(0,1);
  // The strand's colour runs along its texture direction but stays inside
  // the root triangle's texture footprint: a strand reaches up to ~2.4
  // triangle widths past its root (strays more), and in the character's
  // atlas that read neighbouring islands (pale strays, off-colour stripes).
  float2 uvLo=min(c0.uv,min(c1.uv,c2.uv)),uvHi=max(c0.uv,max(c1.uv,c2.uv));
  // Varied strand width and tone, so individual hairs read.
  o.uv=clamp(uv+along*(s/perUv),uvLo,uvHi);o.reference=furTextureRef;
  o.tint=(.8+.4*furHash(seed+5u))*(.8+.4*furHash(clump*5u+22u))*lerp(.4,1,saturate(layer+stray));
  furRibbon(o,clip,p,rootDp,dir,n,furWidth*radius*widen*(.6+furHash(seed+9u))*(1-.3*stray),t,side,fade*speck*setWeight);
  o.t=.75;
  return o;
 }
 if(rootLength<=0)return o;
 // Fur armour: fur texels only, and only in triangles wholly on fur. A
 // strand leans up to its length past its root, so roots on a triangle that
 // reaches bare art (fangs, muzzle, a loincloth's edge) laid strands over it.
 if(c0.role>5.5&&(!furStrandTexel(uv)||!furStrandTriangle(c0.uv,c1.uv,c2.uv)))return o;
 // One length from every side: longer where seen edge-on, strands grew and
 // shrank as their part turned.
 float len=rootLength*(.75+.5*furHash(seed+4u))*1.2;
 // Tufts: strands of one triangle region pull their tips toward a shared point.
 uint clump=tri*131u+strand/5u;
 float3 pull=float3(furHash(clump*3u+11u),furHash(clump*3u+12u),furHash(clump*3u+13u))-.5;
 float3 restP=furRestPoint(frame,root),restN=furRestDirection(frame,n);
 pull=mul(frame.turn,pull-restN*dot(pull,restN));
 float3 comb=mul(frame.turn,furComb(restN,frame.forward)),wind=furWind(restP),grow=mul(frame.turn,furGrowth(restP,restN,frame));
 float3 p=root+len*(grow*t*.8+comb*.6*t*t+pull*.6*t*t)+wind*len*.4*t*t;
 float3 dir=grow*.8+(comb*1.2+pull*1.2+wind*.8)*t;
 o.uv=uv;o.reference=furTextureRef;o.tint=.9+.2*furHash(seed+5u);
 furRibbon(o,clip,p,rootDp,dir,n,furWidth*len*widen*(1-.8*t),t,side,1-.5*smoothstep(.65,1,t));
 return o;
}
// Hair shine from one light L, energy-normalised like the gear's GGX lamps
// and the figure lobes (pi-corrected: the renderer's diffuse is albedo times
// the light, so a BRDF f is applied as pi*f). Kajiya-Kay lobes pow(sin,n)
// normalised by (n+2)/(2 pi), shaped after Marschner: R, the cuticle's
// whitish reflection (hair Fresnel 0.046, shifted toward the root, about
// 12 degrees wide); TRT, the broader internal reflection tinted twice by the
// hair colour (shifted toward the tip, about 20 degrees); TT, the light
// through a backlit strand. The tint carries the depth layer's self-shadow.
// Rejected: the artistic peaks (R 0.35, TRT 0.6 albedo at fixed exponents)
// tuned against sun diffuse ~1: point lights deliver 0.1-0.3 at hair range,
// so torches left no visible shine (2026-11-01 same-frame diagnostic).
// The lobes are a fibre's, not a surface's: each pow(sin,n) is normalised
// over the one longitudinal angle, sqrt(n/(2 pi)), and spread around the
// fibre by the azimuthal 1/4 cos(phi/2) at its peak (Marschner, d'Eon), so
// pi*sqrt(n/(2 pi))/4 per lobe. Rejected: the surface Phong factor
// (n+2)/2 without the azimuthal spread, 6-8 times too much: R peaked at 0.6
// and TRT at 3 albedo^2, so where the key comes from the eye (the
// interface studio light: panel doll, portraits, equipment screen) the
// whole front of the hair sat at both peaks and drew about twice its own
// diffuse brightness (silver or golden hair over a darker body).
float3 furHairShine(float3 T,float3 N,float3 V,float3 L,float3 albedo,float tint){
 float3 H=normalize(L+V);
 float3 T1=normalize(T-N*.1),T2=normalize(T+N*.15);
 float th1=dot(T1,H),th2=dot(T2,H);
 // pow(sin,n)=pow(1-cos^2,n/2); pi*sqrt(n/(2 pi))/4: n 24 1.535, n 8 .886, n 4 .627.
 float r=.046*1.535*pow(saturate(1-th1*th1),12);       // n 24
 float trt=.15*.886*pow(saturate(1-th2*th2),4);        // n 8, times albedo^2 below
 float tt=.1*.627*pow(saturate(-dot(V,L)),4);          // n 4
 return saturate(dot(N,L)*.5+.5)*(r*tint+trt*albedo*albedo*4)+tt*albedo;
}
float4 furStrandColor(FurStrandOut i){
 float3 albedo=furShade(furTexel(i.reference,i.uv).rgb*i.tint,i.t);
 float3 T=normalize(i.tangent),V=normalize(i.view),N=normalize(i.n),L=furSun();
 float tl=dot(T,L);float sinTL=sqrt(saturate(1-tl*tl));
 float wrap=saturate(dot(N,L)*.5+.5);
 float facing=lerp(.3,1,sinTL)*wrap;
 float visibility;
 // The shadow filter turns its taps by one rotation per strand (its seed),
 // not per screen pixel: every pixel of a strand looks up the same root, so
 // the per-pixel rotation was the only thing varying along it - salt-and-
 // pepper on the hair's self-shadow (fur_debug 4 run, 97523671) that
 // crawled as the hair moved across the screen's fixed pattern.
 float3 c=furLight(albedo,i.wp,N,facing,i.shadowSeed,i.root,N,visibility);
 float3 H=normalize(L+V);
 [branch]if(furKind==1){
  // Hair: the shine of the sun (furHairShine), shadowed at the root.
  c+=nativeWorldSunDiffuse.rgb*visibility*furHairShine(T,N,V,L,albedo,i.tint);
  // The same lobes for every point light in reach (torches, lamps, fires):
  // the sun alone left hair without shine in caves and at night. Falloff and
  // strength as furLight's diffuse term; glow-only lights (w < 0) add none.
  uint2 range=nativePointLightRange(i.wp);
  [loop]for(uint k=range.x;k<range.y;++k){
   NativePointLight light=nativePointLights[nativePointLightGrid[k]];
   if(light.color.w<0)continue;
   float3 delta=light.centerInverseRadiusSquared.xyz-i.wp;float d2=dot(delta,delta);
   float reach=1-d2*light.centerInverseRadiusSquared.w;if(reach<=0)continue;
   c+=light.color.rgb*(reach*reach*(light.color.w>0?.65:1))*furHairShine(T,N,V,delta*rsqrt(max(d2,1e-12)),albedo,i.tint);
  }
  return float4(furFog(c,i.p,i.wp),i.alpha);
 }
 // Kajiya-Kay: a primary highlight shifted toward the tip and a tinted secondary one.
 float3 T1=normalize(T+N*.08),T2=normalize(T-N*.12);
 float th1=dot(T1,H),th2=dot(T2,H);
 float s1=pow(sqrt(saturate(1-th1*th1)),90)*.12,s2=pow(sqrt(saturate(1-th2*th2)),24)*.08;
 c+=nativeWorldSunDiffuse.rgb*visibility*wrap*(s1+s2*albedo);
 return float4(furFog(c,i.p,i.wp),i.alpha);
}
)" R"(
// ---------------------------------------------------- DLSS motion variants
// The same colour plus the object motion targets (D3D11 with DLSS only).
struct FurPlainPixel{float4 color:SV_Target0;float4 ambient:SV_Target3;};
FurPlainPixel furPlainPixel(float4 c){FurPlainPixel o;o.color=c;o.ambient=float4(furAmbient,c.a);return o;}
FurPlainPixel furShellPS(FurShellOut i){float4 c=furShellColor(i);if(c.a<0)discard;return furPlainPixel(c);}
FurPlainPixel furFinPS(FurFinOut i){float4 c=furFinColor(i);if(c.a<0)discard;return furPlainPixel(c);}
FurPlainPixel furStrandPS(FurStrandOut i){return furPlainPixel(furStrandColor(i));}
FurPixel furShellMotionPS(FurShellOut i){float4 c=furShellColor(i);if(c.a<0)discard;return furMotionPixel(c,i.p,i.objectClip,i.cameraClip,i.p.z,1);}
FurPixel furFinMotionPS(FurFinOut i){float4 c=furFinColor(i);if(c.a<0)discard;return furMotionPixel(c,i.p,i.objectClip,i.cameraClip,i.p.z,1);}
// A strand's motion where it covers at least half the pixel.
FurPixel furStrandMotionPS(FurStrandOut i){float4 c=furStrandColor(i);return furMotionPixel(c,i.p,i.objectClip,i.cameraClip,-1,c.a>=.5?1:0);}
// rt_ray_reconstruction (D3D12): the hair depth hull also writes the guide
// targets 5-7 (native_shader.h NativeGuides), unblended, with the colour and
// motion targets masked. Without it the hair pixels kept the guides of what
// lies behind the hair (the head, ear, neck or the background): Ray
// Reconstruction rebuilt those through the hair and the traced add passes
// lit the hair with the light of that surface (user, Karansul, 2026-11-13).
// The hair's own guides: the mesh normal toward the eye, a hair roughness,
// the hair texture as diffuse albedo, a dielectric specular albedo. Both
// alphas 0: no traced light here (kept share 0, not a lit receiver); the
// strands keep their own sun, lamp loop and bounce light volume.
struct FurGuides{float4 normal:SV_Target5;float4 diffuse:SV_Target6;float4 specular:SV_Target7;};
FurGuides furHullGuidePS(FurShellOut i){
 FurGuides g;
 float3 n=dot(i.n,i.n)>1e-8?normalize(i.n):float3(0,0,1);
 if(dot(n,fogEye.xyz-i.wp)<0)n=-n;
 g.normal=float4(n,.45);
 g.diffuse=float4(saturate(furTexel(i.reference,i.uv).rgb),0);
 g.specular=float4(.04,.04,.04,0);
 return g;
}
// The coats' and fur armour's guides by the same rule (user, 2026-12-30: a
// purple-dark edge around fur, the light divided by the albedo of the grass
// or wall behind it). Shells and fins write them with their colour; both
// alphas 0, as the fur lights itself. Fur armour writes them from its
// strands: a hull over the body mesh would take the metal's and leather's.
void furGuides(float3 wp,float3 n,float3 albedo,out float4 normal,out float4 diffuse,out float4 specular){
 n=dot(n,n)>1e-8?normalize(n):float3(0,0,1);
 if(dot(n,fogEye.xyz-wp)<0)n=-n;
 normal=float4(n,.7);diffuse=float4(saturate(albedo),0);specular=float4(.04,.04,.04,0);
}
struct FurGuidePixel{FurPixel pixel;FurGuides guides;};
FurGuidePixel furShellGuidePS(FurShellOut i){
 float4 c=furShellColor(i);if(c.a<0)discard;
 FurGuidePixel o;o.pixel=furMotionPixel(c,i.p,i.objectClip,i.cameraClip,i.p.z,1);
 furGuides(i.wp,i.n,furShade(furTexel(i.reference,i.uv).rgb,i.h),o.guides.normal,o.guides.diffuse,o.guides.specular);
 return o;
}
FurGuidePixel furFinGuidePS(FurFinOut i){
 float4 c=furFinColor(i);if(c.a<0)discard;
 FurGuidePixel o;o.pixel=furMotionPixel(c,i.p,i.objectClip,i.cameraClip,i.p.z,1);
 furGuides(i.wp,i.n,furShade(furTexel(i.reference,i.uv).rgb,i.h),o.guides.normal,o.guides.diffuse,o.guides.specular);
 return o;
}
// A second draw of the strands, where one covers at least half the pixel.
FurGuides furStrandGuidePS(FurStrandOut i){
 if(i.alpha<.5)discard;
 FurGuides g;
 furGuides(i.wp,i.n,furShade(furTexel(i.reference,i.uv).rgb*i.tint,i.t),g.normal,g.diffuse,g.specular);
 return g;
}
)";

struct FurDrawConstants {
    UINT instance, prepared_base, index_offset, triangles;
    UINT world_state, world_generation[2], node_offset;
    UINT node_base, node_count, pose_base, head_node;
    UINT tail_node, shells, strands_per_triangle, segments;
    float head_sphere[4];
    float density, width, length_scale; UINT kind;
    float viewport[2]; UINT list_base, args_offset;
    UINT hair_axis, debug, axis_padding[2];
    UINT texture_ref[2], fog_enable, motion;
    float body_radius, lod_min, lod_full, interface_record;
    float fog_color[4];
    float emissive[4];
    UINT strand_classes[8];
    UINT depth_hull, cull_mode, rest_offset, order_base;
    UINT coat_classes[64];
};
static_assert(sizeof(FurDrawConstants) % 16 == 0, "FurDraw constant layout");

enum FurProgram : unsigned { fur_shell_vs, fur_shell_ps, fur_fin_vs, fur_fin_ps, fur_count_cs, fur_strand_vs,
    fur_strand_ps, fur_shell_motion_ps, fur_fin_motion_ps, fur_strand_motion_ps, fur_order_cs, fur_hull_guide_ps,
    fur_hair_strand_vs, fur_hair_build_cs, fur_shell_guide_ps, fur_fin_guide_ps, fur_strand_guide_ps, fur_program_count };
// The strand stage compiled per kind (FUR_HAIR_STRANDS: hair): one shader
// with both paths was over the size gate with hair model v4 (furStrandVS).
constexpr D3D_SHADER_MACRO kFurHairDefines[] = {{"FUR_HAIR_STRANDS", "1"}, {nullptr, nullptr}};
struct FurEntry { const char* entry; const char* profile; const D3D_SHADER_MACRO* defines; };
constexpr FurEntry kFurEntries[fur_program_count] = {
    {"furShellVS", "vs_5_0", nullptr}, {"furShellPS", "ps_5_0", nullptr}, {"furFinVS", "vs_5_0", nullptr}, {"furFinPS", "ps_5_0", nullptr},
    {"furStrandCountCS", "cs_5_0", nullptr}, {"furStrandVS", "vs_5_0", nullptr}, {"furStrandPS", "ps_5_0", nullptr},
    {"furShellMotionPS", "ps_5_0", nullptr}, {"furFinMotionPS", "ps_5_0", nullptr}, {"furStrandMotionPS", "ps_5_0", nullptr},
    {"furStrandOrderCS", "cs_5_0", nullptr}, {"furHullGuidePS", "ps_5_0", nullptr}, {"furStrandVS", "vs_5_0", kFurHairDefines},
    {"hairBuildCS", "cs_5_0", nullptr}, {"furShellGuidePS", "ps_5_0", nullptr}, {"furFinGuidePS", "ps_5_0", nullptr},
    {"furStrandGuidePS", "ps_5_0", nullptr}};

constexpr UINT kFurSegments = 4, kHairSegments = 6, kFurStrandSlots = 192, kHairStrandSlots = 256;

// Pipeline state shared by both backends.
D3D11_RASTERIZER_DESC fur_raster_desc() noexcept {
    D3D11_RASTERIZER_DESC raster{}; raster.FillMode = D3D11_FILL_SOLID; raster.CullMode = D3D11_CULL_NONE; raster.DepthClipEnable = TRUE;
    return raster;
}
D3D11_DEPTH_STENCIL_DESC fur_depth_desc(bool write) noexcept {
    D3D11_DEPTH_STENCIL_DESC depth{}; depth.DepthEnable = TRUE; depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    depth.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    return depth;
}
}  // namespace

constexpr char kHairBuildShader[] = R"(
// v4 hair records' track measure on the GPU (the CPU builder is
// hair_v4_records in retained_static_submission.cpp, which this follows line
// for line): one thread per sample strand and way. Each thread rebuilds its
// sample strand from its triangle's data (the same hash, faceN and clump
// turn), marches it against the hair mesh's distance (the same hashed grid of
// cells and the same ball cull, closest point and ties) and writes its
// measure in units of the triangle's size, or -1 for a sample the CPU skips.
struct HairBuildTri { float3 a; float pad0; float3 b; float pad1; float3 c; float pad2; float3 n; float pad3; float4 ball; };
struct HairBuildSample { float3 p0; float size; float3 e1; float bend0; float3 e2; float bend1; float3 n0; uint flags;
                         float3 n1; float pad1; float3 n2; float pad2; float3 tangent; float pad3; float3 face; float pad4; };
cbuffer HairBuildConstants : register(b8) {
    float hbTol, hbSide, hbEps, hbTie;        // head-radius scaled
    float hbSign, hbCell, hbCap, hbFlat;      // winding; grid cell; cap factor; 1: every bend 0 (the bend-drop pass)
    uint hbBase, hbCount, hbMask, hbSubset;   // first sample-way of this dispatch; sample-ways in the job; grid table mask; 1: triangle ids from hbList
    float hbOverLo, hbOverHi, hbOutLo, hbOutHi;
    float hbFaceFrom, hbFaceTo, hbPad0, hbPad1;
};
StructuredBuffer<HairBuildTri> hbTris : register(t87);        // the distance mesh (valid triangles)
StructuredBuffer<HairBuildSample> hbSamples : register(t88);  // per hair triangle (flags bit 0: grows strands, bit 1: hangs)
StructuredBuffer<uint4> hbTable : register(t89);              // grid cells: key low, key high, first, count (count 0: empty)
StructuredBuffer<uint> hbCells : register(t90);               // the cells' triangle lists, in the CPU grid's order
StructuredBuffer<uint> hbList : register(t91);                // the bend-drop pass's triangles
RWStructuredBuffer<float> hbOut : register(u0);

float hbSmooth(float a, float b, float x) { float t = saturate((x - a) / (b - a)); return t * t * (3 - 2 * t); }
float3 hbUnit(float3 x) { float l = length(x); return l > 1e-20 ? x * (1 / l) : float3(0, 0, 0); }
float hbHash(uint x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return float(x >> 8) * (1.0 / 16777216.0);
}
// Closest point of triangle abc to p (Ericson; as hv4::closest).
float3 hbClosest(float3 p, float3 a, float3 b, float3 c) {
    float3 ab = b - a, ac = c - a, ap = p - a;
    float d1 = dot(ab, ap), d2 = dot(ac, ap); if (d1 <= 0 && d2 <= 0) return a;
    float3 bp = p - b; float d3 = dot(ab, bp), d4 = dot(ac, bp); if (d3 >= 0 && d4 <= d3) return b;
    float vc = d1 * d4 - d3 * d2; if (vc <= 0 && d1 >= 0 && d3 <= 0) return a + ab * (d1 / (d1 - d3));
    float3 cp = p - c; float d5 = dot(ab, cp), d6 = dot(ac, cp); if (d6 >= 0 && d5 <= d6) return c;
    float vb = d5 * d2 - d1 * d6; if (vb <= 0 && d2 >= 0 && d6 <= 0) return a + ac * (d2 / (d2 - d6));
    float va = d3 * d6 - d5 * d4;
    if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    float den = 1 / (va + vb + vc); return a + ab * (vb * den) + ac * (vc * den);
}
// The grid cell of p: its first list entry and count (0: none). The key is
// hv4::Distance::key's 63 bits, split in two words; the table is open
// addressing on hbCellHash, built by the CPU (hair_v4_gpu_grid).
uint hbCellHash(uint lo, uint hi) { uint x = lo ^ (hi * 0x9e3779b9u); x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; return x; }
uint2 hbFindCell(float3 p) {
    int3 c = int3(floor(p / hbCell));
    uint3 m = uint3(c) & 0x1fffffu;
    uint lo = m.z | (m.y << 21), hi = (m.y >> 11) | (m.x << 10);
    uint slot = hbCellHash(lo, hi) & hbMask;
    [loop] for (uint probe = 0; probe <= hbMask; ++probe) {
        uint4 e = hbTable[slot];
        if (e.w == 0) return uint2(0, 0);
        if (e.x == lo && e.y == hi) return e.zw;
        slot = (slot + 1) & hbMask;
    }
    return uint2(0, 0);
}
// hv4::Distance: the distance from p to the mesh (1e9 beyond the grid), its
// offset from the nearest point (off) and how squarely the nearest faces lie
// under it, looking the strand's way (over). The CPU keeps the candidates
// within the tie of the running minimum (64 at most) and takes over from
// those within the tie of the final one; that set is every candidate within
// the tie of the final minimum, found here by a second walk of the list.
float hbDistance(float3 p, float3 own, out float3 off, out float over) {
    float best = 1e9; over = 1; off = float3(0, 0, 0);
    uint2 list = hbFindCell(p);
    if (list.y == 0) return best;
    [loop] for (uint k = 0; k < list.y; ++k) {
        HairBuildTri t = hbTris[hbCells[list.x + k]];
        if (length(p - t.ball.xyz) - t.ball.w >= best + hbTie) continue;
        float3 o = p - hbClosest(p, t.a, t.b, t.c); float d = length(o);
        if (d < best) { best = d; off = o; }
    }
    bool nearby = false; float nearOver = 0;
    [loop] for (uint j = 0; j < list.y; ++j) {
        HairBuildTri t = hbTris[hbCells[list.x + j]];
        if (length(p - t.ball.xyz) - t.ball.w > best + hbTie) continue;
        float3 o = p - hbClosest(p, t.a, t.b, t.c); float d = length(o);
        if (d > best + hbTie) continue;
        nearby = true;
        nearOver = max(nearOver, d > 1e-12 ? abs(dot(o, t.n)) / d * hbSmooth(.3, .7, dot(t.n, own) * hbSign) : 1.0);
    }
    if (nearby) over = nearOver;
    return best;
}

[numthreads(64, 1, 1)] void hairBuildCS(uint3 id : SV_DispatchThreadID) {
    uint g = hbBase + id.x;
    if (g >= hbCount) return;
    uint local = g >> 6, k = (g >> 1) & 31u, way = g & 1u;
    uint t = hbSubset != 0 ? hbList[local] : local;
    HairBuildSample s = hbSamples[t];
    float result = -1;
    if ((s.flags & 1u) != 0) {
        bool hang = (s.flags & 2u) != 0;
        uint seed = t * 7919u + k * 104729u;
        float a = hbHash(seed + 1), b = hbHash(seed + 2); if (a + b > 1) { a = 1 - a; b = 1 - b; }
        float3 root = s.p0 + s.e1 * a + s.e2 * b;
        float3 n = hbUnit(s.n0 + (s.n1 - s.n0) * a + (s.n2 - s.n0) * b);
        if (dot(n, n) != 0) {
            float3 fnv = hbUnit(s.face), f = dot(fnv, n) < 0 ? -fnv : fnv;
            float3 nT = n;
            float w = hbSmooth(hbFaceFrom, hbFaceTo, dot(f, n));
            if (w > 0) nT = hbUnit(n * (1 - w) + f * w);
            const float3 z = float3(0, 0, 1);
            float3 T = hang ? s.face * (dot(z, s.face) / dot(s.face, s.face)) - z : s.tangent - nT * dot(s.tangent, nT);
            if (dot(T, T) >= 1e-16) {
                T = hbUnit(T);
                float turn = hang ? 0 : (hbHash(seed + 21) - .5) * .35;
                float3 Bn = cross(hang ? n : nT, T);
                T = hbUnit(T * cos(turn) + Bn * sin(turn));
                // p(x) = root + A x + B x^2, x >= 0 along the way.
                float cap = hbCap * s.size, bend = hbFlat != 0 ? 0 : (way == 0 ? s.bend0 : s.bend1);
                float3 A = way == 0 ? T : -T, B = n * (-.5 * bend / s.size);
                float speed = length(A) + 2 * length(B) * cap;
                float at = 0, ok = 0, stop = -1;
                [loop] for (uint i = 0; i < 600; ++i) {
                    float3 q = root + A * at + B * (at * at);
                    float3 off; float over;
                    float d = hbDistance(q, n, off, over);
                    float limit = hbTol;
                    if (d > .25 * hbSide) {
                        float out_ = max(0, dot(hbUnit(A + B * (2 * at)), off)) / d;   // heading straight out: 1
                        float beside = 1 - hbSmooth(hbOverLo, hbOverHi, over);
                        limit = hbTol + (hbSide - hbTol) * beside * (1 - hbSmooth(hbOutLo, hbOutHi, out_));
                    }
                    if (d > limit) { stop = ok; break; }   // stepped past: back to the last place within its limit
                    ok = at;
                    if (at >= cap) { stop = cap; break; }
                    float go = min(limit - d, 2 * hbSide) / speed;   // short steps: an outline is not stepped far over
                    if (go < hbEps) { stop = at; break; }
                    at = min(at + go, cap);
                }
                result = (stop < 0 ? ok : stop) / s.size;
            }
        }
    }
    hbOut[g] = result;
}
)";

void append_fur_shader_programs(std::vector<ShaderProgram>& out) {
    static const std::string source = owned_native_shader_source() + kFurShader + kHairBuildShader;
    for (const auto& entry : kFurEntries)
        out.push_back({source, "fur", entry.defines, entry.entry, entry.profile, D3DCOMPILE_OPTIMIZATION_LEVEL3});
}

struct Renderer::FurState {
    std::future<std::array<ComPtr<ID3DBlob>, fur_program_count>> compile;
    bool ready = false;
    ComPtr<ID3D11VertexShader> shell_vs, fin_vs, strand_vs, hair_strand_vs;
    ComPtr<ID3D11PixelShader> shell_ps, fin_ps, strand_ps, shell_motion_ps, fin_motion_ps, strand_motion_ps;
    ComPtr<ID3D11ComputeShader> count_cs, order_cs;
    // The v4 hair records' GPU march (step_hair_build): one job at a
    // time, uploaded, dispatched and read back over frames.
    ComPtr<ID3D11ComputeShader> hair_build_cs;
    ComPtr<ID3D11Buffer> hair_build_constants;
    struct HairBuild {
        std::shared_ptr<HairV4GpuJob> job;
        ComPtr<ID3D11Buffer> buffers[5], out, staging;   // tris, samples, table, cells, list
        ComPtr<ID3D11ShaderResourceView> srvs[5];
        ComPtr<ID3D11UnorderedAccessView> uav;
        unsigned upload = 0; std::size_t uploaded = 0;  // the buffer being filled, its bytes so far
        UINT next = 0, chunk = 1024;                    // the next sample-way to dispatch; sample-ways a frame
        bool copied = false;
        struct Timing { ComPtr<ID3D11Query> disjoint, begin, end; UINT count; };
        std::vector<Timing> timings;
        std::uint64_t frame = UINT64_MAX;
        // D3D12 (the x64 host): the same buffers as host resources, and the
        // readback ticket (request_readback / poll_readback).
        bool d3d12 = false;
        D3D12BufferRef buffers12[5], out12;
        std::uint64_t ticket = 0;
    } hair_build;
    ComPtr<ID3D11RasterizerState> raster, raster_clip;   // raster_clip: scissor (an interface record's clip)
    ComPtr<ID3D11DepthStencilState> depth_write, depth_test;
    // Opaque layers and blended strands; the motion variants also write the
    // DLSS object motion and depth targets (kept where the output alpha is 1).
    ComPtr<ID3D11BlendState> opaque, blend, opaque_motion, blend_motion;
    ComPtr<ID3D11BlendState> no_colour;   // the hair depth hull: depth only
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Buffer> nodes;
    ComPtr<ID3D11ShaderResourceView> nodes_srv;
    UINT node_capacity = 0;
    // Strand list (uint4 per draw and per furred triangle in view) and indirect arguments (16 bytes per draw).
    ComPtr<ID3D11Buffer> list, args;
    ComPtr<ID3D11ShaderResourceView> list_srv;
    ComPtr<ID3D11UnorderedAccessView> list_uav, args_uav;
    UINT list_capacity = 0, args_capacity = 0;
    // D3D12 backend: the same programs (the host's DXIL table builds their
    // pipelines; the start warms every recorded one) and buffers.
    std::vector<ShaderProgram> programs12;
    D3D12BufferRef nodes12, list12, args12;
    std::vector<FurNodeGpu> node_upload;
    std::unordered_map<const FurProfile*, UINT> node_offsets;
    std::uint32_t reported = 0;   // contract failures already logged (one bit each)
    std::set<std::pair<unsigned, std::string>> reported_units;   // unit record failures logged (kind, model)
};

// One log line per failure kind; the affected fur is omitted.
static void fur_report(std::uint32_t& reported, unsigned bit, const char* reason, D3D12Frame* d3d12) {
    if (d3d12) d3d12->omit(reason, false);   // named in host.log and F11 (once a name)
    if (reported & (1u << bit)) return;
    reported |= 1u << bit;
    OutputDebugStringA((std::string("EID3D11 ") + reason + "; that fur omitted.\n").c_str());
    bridge_append_probe_event("fur_omitted", reason);   // readable without a debugger (bridge.jsonl)
}
// A unit record's fur omitted: one log line per failure kind and model, so a
// second model losing its fur (a hair part: its mesh hidden, nothing drawn)
// is never silent after the first.
static void fur_report_unit(std::set<std::pair<unsigned, std::string>>& reported, unsigned bit, const char* reason, const std::string& model,
                            D3D12Frame* d3d12) {
    if (d3d12) d3d12->omit(reason, false);
    if (!reported.emplace(bit, model).second) return;
    const std::string text = std::string(reason) + " (" + model + ")";
    OutputDebugStringA(("EID3D11 " + text + "; that fur omitted.\n").c_str());
    bridge_append_probe_event("fur_omitted", text.c_str());
}

void Renderer::release_fur() noexcept {
    // Also while the fur shaders still compile (the path "expected", not yet
    // available): withdrawn, so queued hair jobs march on the CPU instead of
    // waiting and a load does not hold on "hair strands" to its cap. A new
    // fur set-up expects it again.
    if (fur_) {
        hair_v4_gpu_set_available(false);   // clears expected; queued jobs fail: their workers march on the CPU
        hair_v4_gpu_finish(fur_->hair_build.job, false);
    }
    fur_.reset(); fur_failed_ = false;
}

// One frame's share of the v4 hair records' GPU march (D3D11; the
// hair worker waits for it, retained_static_submission.cpp
// hair_v4_gpu_measure). Never more than one step a frame, each bounded: an
// upload of at most 512 KB, or one dispatch sized toward .5 ms of GPU time by
// the last chunk's timestamps (from 1024 sample-ways; down to 64), or the copy
// for readback, or a readback mapped without waiting. Play never waits on it; a69's records show until it lands.
bool Renderer::fur_has_hair_build() const noexcept { return fur_ && (fur_->hair_build_cs || fur_->hair_build.d3d12); }
void Renderer::step_hair_build() noexcept try {
    auto& fur = *fur_;
    auto& hb = fur.hair_build;
    if (hb.frame == native_frame_index_) return;
    hb.frame = native_frame_index_;
    // While the load screen holds (the reveal waits on "hair strands"): no
    // frame budget; a whole job goes up, runs and is copied in this frame,
    // in dispatches of at most 65536 sample-ways (no single long GPU job: a
    // weak GPU would hit its timeout on a 37k-triangle mesh in one).
    const bool loading = load_reveal_holding_.load();
    // Resolved timestamps: the job's GPU time, and the next chunk's size.
    for (auto it = hb.timings.begin(); it != hb.timings.end();) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{}; UINT64 begin = 0, end = 0;
        if (context_->GetData(it->disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(it->begin.Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(it->end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) { ++it; continue; }
        if (!disjoint.Disjoint && disjoint.Frequency && end > begin) {
            const double ms = double(end - begin) * 1000.0 / double(disjoint.Frequency);
            if (hb.job) hb.job->gpu_ms += ms;
            // Toward .5 ms a frame (a dense helmet mesh costs ~100x a sparse one a sample).
            if (ms > 0) hb.chunk = (std::max)(UINT(std::clamp(double(it->count) * .5 / ms, 64.0, 1048576.0)) & ~63u, 64u);
        }
        it = hb.timings.erase(it);
    }
    const auto drop = [&](bool ok) {
        hair_v4_gpu_finish(hb.job, ok);
        hb.job.reset();
        for (auto& b : hb.buffers) b.Reset();
        for (auto& v : hb.srvs) v.Reset();
        hb.out.Reset(); hb.staging.Reset(); hb.uav.Reset();
        hb.upload = 0; hb.uploaded = 0; hb.next = 0; hb.copied = false; hb.timings.clear();
    };
    if (hb.job) {
        bool abandoned;
        { std::lock_guard<std::mutex> lock(hb.job->mutex); abandoned = hb.job->state == HairV4GpuJob::abandoned; }
        if (abandoned) hb.job.reset();   // its worker marches on the CPU; the buffers go below
    }
    if (!hb.job) {
        if (hb.buffers[0]) drop(false);
        hb.job = hair_v4_gpu_take();
        if (!hb.job) return;
        // Empty buffers (no copy now); the data goes up over the next frames.
        auto& job = *hb.job;
        const struct { const void* data; std::size_t bytes; UINT stride; } inputs[5]{
            {job.tris.data(), job.tris.size() * 4, 80}, {job.samples.data(), job.samples.size() * 4, 128},
            {job.table.data(), job.table.size() * 4, 16}, {job.cells.data(), job.cells.size() * 4, 4}, {job.list.data(), job.list.size() * 4, 4}};
        for (unsigned k = 0; k < 5; ++k) {
            D3D11_BUFFER_DESC desc{}; desc.ByteWidth = UINT((std::max)(inputs[k].bytes, std::size_t(inputs[k].stride)));
            desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; desc.StructureByteStride = inputs[k].stride;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &hb.buffers[k])) ||
                FAILED(device_->CreateShaderResourceView(hb.buffers[k].Get(), nullptr, &hb.srvs[k]))) return drop(false);
        }
        D3D11_BUFFER_DESC out{}; out.ByteWidth = (std::max)(job.c.count, 1u) * 4; out.Usage = D3D11_USAGE_DEFAULT;
        out.BindFlags = D3D11_BIND_UNORDERED_ACCESS; out.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; out.StructureByteStride = 4;
        D3D11_BUFFER_DESC staging = out; staging.Usage = D3D11_USAGE_STAGING; staging.BindFlags = 0; staging.MiscFlags = 0;
        staging.StructureByteStride = 0; staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateBuffer(&out, nullptr, &hb.out)) || FAILED(device_->CreateUnorderedAccessView(hb.out.Get(), nullptr, &hb.uav)) ||
            FAILED(device_->CreateBuffer(&staging, nullptr, &hb.staging))) return drop(false);
        if (!loading) return;
    }
    auto& job = *hb.job;
    if (hb.upload < 5) {
        const struct { const void* data; std::size_t bytes, stride; } inputs[5]{
            {job.tris.data(), job.tris.size() * 4, 80}, {job.samples.data(), job.samples.size() * 4, 128},
            {job.table.data(), job.table.size() * 4, 16}, {job.cells.data(), job.cells.size() * 4, 4}, {job.list.data(), job.list.size() * 4, 4}};
        std::size_t budget = loading ? SIZE_MAX : 512u << 10;
        while (hb.upload < 5) {
            const auto& in = inputs[hb.upload];
            // Whole elements only: a structured buffer's update box that cuts
            // an element left the whole buffer empty (laptop gate runs 1-2,
            // every mesh whose upload split was built bare).
            const std::size_t part = (std::min)(budget, in.bytes - hb.uploaded) / in.stride * in.stride;
            if (!part && hb.uploaded < in.bytes) break;   // the rest next frame
            if (part) {
                D3D11_BOX box{UINT(hb.uploaded), 0, 0, UINT(hb.uploaded + part), 1, 1};
                context_->UpdateSubresource(hb.buffers[hb.upload].Get(), 0, &box, static_cast<const std::uint8_t*>(in.data) + hb.uploaded, 0, 0);
            }
            hb.uploaded += part; budget -= part;
            if (hb.uploaded >= in.bytes) { ++hb.upload; hb.uploaded = 0; }
        }
        if (!loading || hb.upload < 5) return;
    }
    while (hb.next < job.c.count) {
        const UINT count = (std::min)(loading ? 65536u : hb.chunk, job.c.count - hb.next);
        HairV4GpuJob::Constants c = job.c; c.base = hb.next;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(fur.hair_build_constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return drop(false);
        std::memcpy(mapped.pData, &c, sizeof(c));
        context_->Unmap(fur.hair_build_constants.Get(), 0);
        FurState::HairBuild::Timing timing{}; timing.count = count;
        D3D11_QUERY_DESC disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, stamp{D3D11_QUERY_TIMESTAMP, 0};
        const bool timed = SUCCEEDED(device_->CreateQuery(&disjoint, &timing.disjoint)) && SUCCEEDED(device_->CreateQuery(&stamp, &timing.begin)) &&
                           SUCCEEDED(device_->CreateQuery(&stamp, &timing.end));
        transition_profile_pass("fur_hair_build");
        if (timed) { context_->Begin(timing.disjoint.Get()); context_->End(timing.begin.Get()); }
        context_->CSSetShader(fur.hair_build_cs.Get(), nullptr, 0);
        context_->CSSetConstantBuffers(8, 1, fur.hair_build_constants.GetAddressOf());
        ID3D11ShaderResourceView* srvs[5]{hb.srvs[0].Get(), hb.srvs[1].Get(), hb.srvs[2].Get(), hb.srvs[3].Get(), hb.srvs[4].Get()};
        context_->CSSetShaderResources(87, 5, srvs);
        context_->CSSetUnorderedAccessViews(0, 1, hb.uav.GetAddressOf(), nullptr);
        context_->Dispatch((count + 63) / 64, 1, 1);
        ID3D11ShaderResourceView* no_srvs[5]{}; ID3D11UnorderedAccessView* no_uav = nullptr; ID3D11Buffer* no_cb = nullptr;
        context_->CSSetShaderResources(87, 5, no_srvs);
        context_->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        context_->CSSetConstantBuffers(8, 1, &no_cb);
        if (timed) { context_->End(timing.end.Get()); context_->End(timing.disjoint.Get()); hb.timings.push_back(std::move(timing)); }
        hb.next += count;
        ++job.frames;
        if (!loading) return;
    }
    if (!hb.copied) { context_->CopyResource(hb.staging.Get(), hb.out.Get()); hb.copied = true; return; }
    if (job.out.size() != job.c.count) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (context_->Map(hb.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK) return;
        job.out.assign(static_cast<const float*>(mapped.pData), static_cast<const float*>(mapped.pData) + job.c.count);
        context_->Unmap(hb.staging.Get(), 0);
    }
    if (!hb.timings.empty()) return;   // its last chunks' times first (the next frames)
    drop(true);
} catch (...) {
    if (fur_) { hair_v4_gpu_finish(fur_->hair_build.job, false); fur_->hair_build.job.reset(); }
}

// The same on D3D12 (the x64 host): one job at a time, the same phases and
// budgets (whole jobs while the load screen holds), host buffers written in
// stream order from the bulk upload pool, a non-blocking readback. Inside
// the world flush's recording (draw_fur_records). No timestamps here: the
// job's GPU time is the fur_hair_build pass in a capture; a play chunk is a
// fixed 8192 sample-ways.
void Renderer::step_hair_build12() noexcept try {
    auto& fur = *fur_;
    auto& hb = fur.hair_build;
    if (hb.frame == native_frame_index_) return;
    hb.frame = native_frame_index_;
    const bool loading = load_reveal_holding_.load();
    const auto unbind = [&] {
        for (unsigned k = 0; k < 5; ++k) d3d12_->set_resource(87 + k, static_cast<const D3D12Buffer*>(nullptr));
        d3d12_->set_unordered(0, static_cast<const D3D12Buffer*>(nullptr));
    };
    const auto drop = [&](bool ok) {
        hair_v4_gpu_finish(hb.job, ok);
        hb.job.reset();
        for (auto& b : hb.buffers12) b.reset();
        hb.out12.reset(); hb.ticket = 0;
        hb.upload = 0; hb.uploaded = 0; hb.next = 0; hb.copied = false;
    };
    if (hb.job) {
        bool abandoned;
        { std::lock_guard<std::mutex> lock(hb.job->mutex); abandoned = hb.job->state == HairV4GpuJob::abandoned; }
        if (abandoned) drop(false);
    }
    if (!hb.job) {
        hb.job = hair_v4_gpu_take();
        if (!hb.job) return;
        auto& job = *hb.job;
        const UINT64 bytes[5]{job.tris.size() * 4ull, job.samples.size() * 4ull, job.table.size() * 4ull, job.cells.size() * 4ull, job.list.size() * 4ull};
        const UINT strides[5]{80, 128, 16, 4, 4};
        for (unsigned k = 0; k < 5; ++k)
            if (FAILED(d3d12_->create_buffer((std::max)(bytes[k], UINT64(strides[k])), strides[k], 0, hb.buffers12[k]))) return drop(false);
        if (FAILED(d3d12_->create_buffer(UINT64((std::max)(job.c.count, 1u)) * 4, 4, kD3D12BufferUnordered, hb.out12))) return drop(false);
        if (!loading) return;
    }
    auto& job = *hb.job;
    if (hb.upload < 5) {
        const struct { const void* data; std::size_t bytes, stride; } inputs[5]{
            {job.tris.data(), job.tris.size() * 4, 80}, {job.samples.data(), job.samples.size() * 4, 128},
            {job.table.data(), job.table.size() * 4, 16}, {job.cells.data(), job.cells.size() * 4, 4}, {job.list.data(), job.list.size() * 4, 4}};
        std::size_t budget = loading ? SIZE_MAX : 512u << 10;
        while (hb.upload < 5) {
            const auto& in = inputs[hb.upload];
            const std::size_t part = (std::min)(budget, in.bytes - hb.uploaded) / in.stride * in.stride;
            if (!part && hb.uploaded < in.bytes) break;
            if (part && FAILED(d3d12_->write_buffer_bulk(*hb.buffers12[hb.upload], hb.uploaded,
                                                          static_cast<const std::uint8_t*>(in.data) + hb.uploaded, part)))
                return drop(false);
            hb.uploaded += part; budget -= part;
            if (hb.uploaded >= in.bytes) { ++hb.upload; hb.uploaded = 0; }
        }
        if (!loading || hb.upload < 5) return;
    }
    if (hb.next < job.c.count) {
        transition_profile_pass("fur_hair_build");
        for (unsigned k = 0; k < 5; ++k) d3d12_->set_resource(87 + k, hb.buffers12[k].get());
        d3d12_->set_unordered(0, hb.out12.get());
        while (hb.next < job.c.count) {
            const UINT count = (std::min)(loading ? 65536u : 8192u, job.c.count - hb.next);
            HairV4GpuJob::Constants c = job.c; c.base = hb.next;
            d3d12_->set_constants(8, &c, sizeof(c));
            if (FAILED(d3d12_->dispatch(fur.programs12[fur_hair_build_cs], (count + 63) / 64, 1, 1))) { unbind(); return drop(false); }
            hb.next += count;
            ++job.frames;
            if (!loading) break;
        }
        unbind();
        if (hb.next < job.c.count || !loading) return;
    }
    if (!hb.copied) {
        if (FAILED(d3d12_->request_readback(*hb.out12, UINT64(job.c.count) * 4, hb.ticket, "hair_build"))) return drop(false);
        hb.copied = true;
        return;
    }
    std::vector<std::uint8_t> bytes;
    const HRESULT polled = d3d12_->poll_readback(hb.ticket, bytes);
    if (polled == S_FALSE) return;
    if (FAILED(polled) || bytes.size() < std::size_t(job.c.count) * 4) return drop(false);
    job.out.resize(job.c.count);
    std::memcpy(job.out.data(), bytes.data(), std::size_t(job.c.count) * 4);
    drop(true);
} catch (...) {
    if (fur_) { hair_v4_gpu_finish(fur_->hair_build.job, false); fur_->hair_build.job.reset(); }
}

// The fur of this flush's unit records (fur_mode 1 shells + fins, 2 undercoat
// + strands). Called inside flush_native (D3D11) or flush_native_d3d12 after
// its colour batches, while the world vertices (t8), pose nodes (t12),
// instances (t13), lighting, fog, shadow and point-light bindings of the
// flush are still bound. Binds what it adds and restores the pipeline state
// it changes.
void Renderer::draw_fur_records() noexcept {
    const int mode = fur_mode();
    if (mode <= 0) { if (fur_ || fur_failed_) release_fur(); return; }
    if (fur_debug_ == 2 || fur_debug_ == 3) return;   // F10 fur_debug: base or wound layer alone
    if (fur_failed_) return;
    // Interface figures after composition (character pane, equipment screen)
    // are owned unit records with the same profiles and bindings: both
    // backends draw their fur into the interface target their colour pass
    // used (the hair colour record is hidden in the strand modes, so without
    // this pass the outfit screen showed no hair at all on D3D12).
    const bool interface12 = d3d12_ && scene_composited_;
    if (d3d12_ ? !interface12 && (!world_d3d12_bound_ || !world_d3d12_) : !device_ || !context_ || !rtv_ || !dsv_) return;
    try {
        if (!fur_) {
            auto state = std::make_shared<FurState>();
            std::vector<ShaderProgram> programs;
            append_fur_shader_programs(programs);
            if (d3d12_) state->programs12 = std::move(programs);
            else state->compile = std::async(std::launch::async, [programs = std::move(programs)]() {
                std::array<ComPtr<ID3DBlob>, fur_program_count> blobs;
                for (unsigned k = 0; k < fur_program_count; ++k) {
                    ComPtr<ID3DBlob> errors;
                    if (FAILED(compile_shader(programs[k], &blobs[k], &errors))) {
                        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
                        blobs = {};
                        break;
                    }
                }
                return blobs;
            });
            fur_ = std::move(state);
            hair_v4_gpu_set_expected(true);   // the hair records' GPU march follows once the shaders are in
            if (!d3d12_) return;
        }
        auto& fur = *fur_;
#if !EID3D11_FUR_ARMOUR
        fur_report(fur.reported, 10, "fur: fur armour needs the S1 material classes (not in this build)", nullptr);
#endif
        const auto fail = [&](const char* reason) {
            hair_v4_gpu_set_available(false);   // queued hair jobs march on the CPU
            fur_failed_ = true;
            OutputDebugStringA((std::string("EID3D11 fur: ") + reason + "; fur omitted.\n").c_str());
            bridge_append_probe_event("fur_omitted", reason);
            if (d3d12_) d3d12_->omit(reason, false);
        };
        if (!fur.ready) {
            if (d3d12_) {
                if (fur.programs12.size() != fur_program_count) return fail("fur programs unavailable (D3D12)");
                fur.ready = true;
                fur.hair_build.d3d12 = true;   // the hair records' GPU march (hairBuildCS as DXIL)
                hair_v4_gpu_set_available(true);
            } else {
                if (fur.compile.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                const auto blobs = fur.compile.get();
                for (const auto& blob : blobs) if (!blob) return fail("fur shaders unavailable");
                const auto vs = [&](unsigned k, ComPtr<ID3D11VertexShader>& out) {
                    return create_shader(device_.Get(), blobs[k]->GetBufferPointer(), blobs[k]->GetBufferSize(), nullptr, &out); };
                const auto ps = [&](unsigned k, ComPtr<ID3D11PixelShader>& out) {
                    return create_shader(device_.Get(), blobs[k]->GetBufferPointer(), blobs[k]->GetBufferSize(), nullptr, &out); };
                const D3D11_RASTERIZER_DESC raster = fur_raster_desc();
                D3D11_RASTERIZER_DESC raster_clip = raster; raster_clip.ScissorEnable = TRUE;
                const D3D11_DEPTH_STENCIL_DESC write = fur_depth_desc(true), test = fur_depth_desc(false);
                D3D11_BLEND_DESC opaque{}; opaque.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                D3D11_BLEND_DESC blend = opaque; auto& target = blend.RenderTarget[0];
                target.BlendEnable = TRUE; target.SrcBlend = D3D11_BLEND_SRC_ALPHA; target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                target.BlendOp = D3D11_BLEND_OP_ADD; target.SrcBlendAlpha = D3D11_BLEND_ZERO; target.DestBlendAlpha = D3D11_BLEND_ONE;
                target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                // Motion variants: the motion (RG) and depth (R) targets take the
                // output where its alpha is 1 and keep their value where it is 0.
                D3D11_BLEND_DESC opaque_motion = opaque, blend_motion = blend;
                D3D11_BLEND_DESC no_colour{}; no_colour.IndependentBlendEnable = TRUE;   // every target's write mask 0
                for (D3D11_BLEND_DESC* desc : {&opaque_motion, &blend_motion}) {
                    desc->IndependentBlendEnable = TRUE;
                    for (UINT k = 1; k < 3; ++k) {
                        auto& rt = desc->RenderTarget[k];
                        rt.BlendEnable = TRUE; rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
                        rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
                        rt.RenderTargetWriteMask = k == 1 ? D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN
                                                          : D3D11_COLOR_WRITE_ENABLE_RED;
                    }
                    desc->RenderTarget[3] = desc->RenderTarget[0];   // the ambient share, as the colour
                }
                D3D11_BUFFER_DESC constants{}; constants.ByteWidth = sizeof(FurDrawConstants); constants.Usage = D3D11_USAGE_DYNAMIC;
                constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER; constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(vs(fur_shell_vs, fur.shell_vs)) || FAILED(ps(fur_shell_ps, fur.shell_ps)) ||
                    FAILED(vs(fur_fin_vs, fur.fin_vs)) || FAILED(ps(fur_fin_ps, fur.fin_ps)) ||
                    FAILED(vs(fur_strand_vs, fur.strand_vs)) || FAILED(vs(fur_hair_strand_vs, fur.hair_strand_vs)) ||
                    FAILED(ps(fur_strand_ps, fur.strand_ps)) ||
                    FAILED(ps(fur_shell_motion_ps, fur.shell_motion_ps)) || FAILED(ps(fur_fin_motion_ps, fur.fin_motion_ps)) ||
                    FAILED(ps(fur_strand_motion_ps, fur.strand_motion_ps)) ||
                    FAILED(create_shader(device_.Get(), blobs[fur_count_cs]->GetBufferPointer(), blobs[fur_count_cs]->GetBufferSize(), nullptr, &fur.count_cs)) ||
                    FAILED(create_shader(device_.Get(), blobs[fur_order_cs]->GetBufferPointer(), blobs[fur_order_cs]->GetBufferSize(), nullptr, &fur.order_cs)) ||
                    FAILED(device_->CreateRasterizerState(&raster, &fur.raster)) || FAILED(device_->CreateRasterizerState(&raster_clip, &fur.raster_clip)) ||
                    FAILED(device_->CreateDepthStencilState(&write, &fur.depth_write)) ||
                    FAILED(device_->CreateDepthStencilState(&test, &fur.depth_test)) ||
                    FAILED(device_->CreateBlendState(&opaque, &fur.opaque)) || FAILED(device_->CreateBlendState(&blend, &fur.blend)) ||
                    FAILED(device_->CreateBlendState(&opaque_motion, &fur.opaque_motion)) ||
                    FAILED(device_->CreateBlendState(&blend_motion, &fur.blend_motion)) ||
                    FAILED(device_->CreateBlendState(&no_colour, &fur.no_colour)) ||
                    FAILED(device_->CreateBuffer(&constants, nullptr, &fur.constants)))
                    return fail("fur pipeline objects unavailable");
                fur.ready = true;
                // The hair records' GPU march: without it the hair worker marches on the CPU.
                D3D11_BUFFER_DESC build{}; build.ByteWidth = sizeof(HairV4GpuJob::Constants); build.Usage = D3D11_USAGE_DYNAMIC;
                build.BindFlags = D3D11_BIND_CONSTANT_BUFFER; build.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (SUCCEEDED(create_shader(device_.Get(), blobs[fur_hair_build_cs]->GetBufferPointer(), blobs[fur_hair_build_cs]->GetBufferSize(),
                        nullptr, &fur.hair_build_cs)) && SUCCEEDED(device_->CreateBuffer(&build, nullptr, &fur.hair_build_constants)))
                    hair_v4_gpu_set_available(true);
                else {
                    hair_v4_gpu_set_available(false);   // queued and later hair jobs march on the CPU
                    fur_report(fur.reported, 11, "fur: the hair records' GPU march is unavailable; hair records are built on the CPU", nullptr);
                }
            }
        }

        // A frame's share of the hair records' GPU march (D3D11; the D3D12
        // host's hair worker marches on the CPU until its path exists).
        if (!d3d12_ && fur.hair_build_cs) step_hair_build();
        if (d3d12_ && fur.hair_build.d3d12 && !interface12) step_hair_build12();

        // This flush's colour records with a fur profile.
        // strand: this item takes strands (fur_coat_strands / fur_hair_strands),
        // else shells and fins.
        // instances: the shell draw's instance count, fins: the fin draw runs
        // (the CPU LOD selection below).
        struct Item { UINT record; UINT kind; bool strand; bool armour; ID3D11ShaderResourceView* classes; const D3D12Texture* classes12;
            FurDrawConstants c;
            UINT instances = 0; bool fins = true;
            // The record's interface clip (a portrait's frame, a panel's
            // aperture), as its colour batch takes it (ui_clip_rect).
            bool clipped = false; RECT scissor{}; };
        std::vector<Item> items;
        fur.node_upload.clear(); fur.node_offsets.clear();
        for (const auto& selected : native_pending_draws_) {
            if (!(selected.passes & 1u) || selected.record >= native_instance_records_.size()) continue;
            const auto& record = native_instance_records_[selected.record];
            if (!record.fur) continue;
            const auto& command = record.command;
            if (command.hud_composition.opacity < 1.f) continue;
            if (!command.mesh || !command.instance.world_geometry || command.instance.pose_node == UINT_MAX ||
                command.world_allocation == UINT_MAX || record.descriptor.world_state != command.world_allocation) {
                fur_report_unit(fur.reported_units, 0, "fur: unit record without prepared world vertices", record.fur->model, d3d12_);
                continue;
            }
            const auto& profile = *record.fur;
            // Hair strands off: a character's hair part keeps its own mesh, no shells.
            if (!fur_hair_strands(mode) && fur_strand_hair_record(&profile, record.fur_node_base, command.instance.flags, 2)) continue;
            const UINT kind = fur_strand_hair_record(&profile, record.fur_node_base, command.instance.flags, mode) ? 1u : 0u;
            if (kind == 1 && (!profile.head_sphere_valid || profile.head_node == UINT32_MAX)) {
                fur_report_unit(fur.reported_units, 1, "fur: hair record without a head part for its scale", profile.model, d3d12_);
                continue;
            }
            if (fur.node_offsets.emplace(&profile, static_cast<UINT>(fur.node_upload.size())).second) {
                fur.node_upload.insert(fur.node_upload.end(), profile.nodes.begin(), profile.nodes.end());
                // The hair triangle records follow the nodes, one an element.
                const auto& border = profile.hair_border;
                for (std::size_t k = 0; k < border.size(); k += 4) {
                    float q[4]{1e9f, 1e9f, 1e9f, 1e9f};
                    std::copy(border.begin() + k, border.begin() + (std::min)(k + 4, border.size()), q);
                    FurNodeGpu packed; std::memcpy(&packed, q, sizeof(packed));
                    fur.node_upload.push_back(packed);
                }
                // Then the rest pose, three rows a node (furNodeFrame).
                if (!profile.rest.empty()) {
                    const auto at = fur.node_upload.size();
                    fur.node_upload.resize(at + profile.rest.size() * 3);
                    std::memcpy(&fur.node_upload[at], profile.rest.data(), profile.rest.size() * sizeof(profile.rest[0]));
                }
            }
            // Fur armour (a profile without a creature coat; its body records):
            // strands in the strand modes, on the atlas' strand-class texels.
            ID3D11ShaderResourceView* classes = nullptr;
            const D3D12Texture* classes12 = nullptr;
            const bool armour = kind == 0 && profile.armour && fur_creature_fur(mode);   // fur armour strands with creature fur
            if (armour) {
#if EID3D11_FUR_ARMOUR
                if (material_level() <= 0) { fur_report(fur.reported, 9, "fur: fur armour needs material_quality 1 or more (material classes)", d3d12_); continue; }
                // The atlas' class texture: D3D11 by the bucket's texture, D3D12
                // by the record's own texture value (batches span textures there).
                bool strand_texels = false, coat_texels = false;
                if (d3d12_) classes12 = material_class_d3d12(command.material_backing, strand_texels, coat_texels);
                else classes = material_class_srv(native_state_buckets_[command.state_bucket].material_key.texture_backing, strand_texels, coat_texels);
                if (!strand_texels) continue;   // no fur on this atlas: nothing to grow
#else
                continue;
#endif
            } else if (kind == 0 && profile.fur) {
                // A creature coat: its atlas' class texture when any texel's
                // class sets the coat (bare horn and bone: antlers and tusks
                // share the head part; a sleek hide, a mane): furCoatTriangle.
                bool strand_texels = false, coat_texels = false;
                if (d3d12_) classes12 = material_class_d3d12(command.material_backing, strand_texels, coat_texels);
                else classes = material_class_srv(native_state_buckets_[command.state_bucket].material_key.texture_backing, strand_texels, coat_texels);
                if (!coat_texels) classes = nullptr, classes12 = nullptr;
            }
            items.push_back({selected.record, kind, kind == 1 || fur_coat_strands(mode) || armour, armour, classes, classes12, {}, 0u, true});
            items.back().clipped = ui_clip_rect(command.hud_composition, command.camp_clip, items.back().scissor);
        }
        if (items.empty() || fur.node_upload.empty()) return;

        // Temporal upscaler object motion: with the motion targets and last
        // frame's world vertices (D3D12: the world pass's, object_motion_ready_d3d12).
        const bool motion = d3d12_ ? !interface12 && object_motion_ready_d3d12() :
            scene_composite_.dlss() && rtv_.Get() == scene_composite_.target() &&
            dlss_previous_world_srv_ && scene_composite_.object_motion_target() && dlss_motion_constants_current();

        // Per-record constants (shared by every stage of that record).
        const auto& config = debug_overlay_.config();
        // fur_quality 0 (low): half the strands and shells, fewer strand segments,
        // no hair-on-body collision; 1 (high) the full set.
        const bool low = configured_integer(config, "fur_quality", 1) <= 0;
        const UINT shells = static_cast<UINT>(std::clamp(configured_integer(config, "fur_shells", 16), 2, 48)) / (low ? 2u : 1u);
        const float strand_scale = low ? .5f : 1.f;
        const UINT fur_segments = low ? 3u : kFurSegments, hair_segments = low ? 4u : kHairSegments;
        const float length_scale = std::clamp(configured_integer(config, "fur_length", 100), 10, 400) / 100.f;
        const float density_scale = std::clamp(configured_integer(config, "fur_density", 100), 10, 400) / 100.f;
        const D3D11_VIEWPORT viewport = target_viewport();
        bool strands = false, shells_and_fins = false;   // any item of each path
        for (const auto& item : items) (item.strand ? strands : shells_and_fins) = true;
        UINT list_entries = 0, fur_strand_draws = 0;
        for (auto& item : items) {
            const auto& record = native_instance_records_[item.record];
            const auto& command = record.command;
            const auto& profile = *record.fur;
            float coat = 0;
            for (const auto& node : profile.nodes) if (node.role != float(fur_role_hair)) coat = (std::max)(coat, node.length);
            auto& c = item.c;
            c.instance = record.descriptor.instance_index; c.prepared_base = command.world_base;
            c.index_offset = command.mesh->index_offset; c.triangles = command.index_count / 3u;
            c.world_state = record.descriptor.world_state;
            c.world_generation[0] = record.descriptor.world_generation_low; c.world_generation[1] = record.descriptor.world_generation_high;
            c.node_offset = fur.node_offsets[&profile]; c.node_base = record.fur_node_base;
            c.node_count = static_cast<UINT>(profile.nodes.size());
            c.rest_offset = profile.rest.empty() ? 0u : c.node_offset + c.node_count + static_cast<UINT>((profile.hair_border.size() + 3) / 4);
            c.pose_base = command.instance.pose_node - record.fur_node_base;
            c.head_node = profile.head_node; c.tail_node = profile.tail_node;
            c.shells = item.armour ? 0u : item.strand ? (item.kind == 1 ? 1u : (std::max)(low ? 2u : 4u, shells / 3u)) : (std::max)(2u, shells);   // strands: undercoats; armour none
            c.length_scale = length_scale; c.kind = item.kind;   // mode 1: hair takes shells (kind 0)
            c.viewport[0] = viewport.Width; c.viewport[1] = viewport.Height;
            c.density = 300.f * density_scale;   // shells and fins: strand cells per UV unit
            std::copy(profile.head_sphere.begin(), profile.head_sphere.end(), c.head_sphere);
            if (!profile.head_sphere_valid) c.head_sphere[3] = 0;
            c.hair_axis = profile.hair_axis;
            c.debug = fur_debug_ == 4 ? 1u : 0u;
            c.texture_ref[0] = command.instance.padding[0]; c.texture_ref[1] = command.instance.padding[1];
            // The record's fog, as its colour batch takes it (native_batch_constants):
            // the bucket's fog state and the stock fog factor in its default
            // specular alpha (prepareNativeVertex).
            {
                const FixedState& fog_state = native_static_frame_ ? *native_static_frame_ : native_state_buckets_[command.state_bucket].state;
                const DWORD fog = fog_state.render[D3DRENDERSTATE_FOGCOLOR];
                c.fog_enable = !scene_composited_ && fog_state.render[D3DRENDERSTATE_FOGENABLE] != 0 ? 1u : 0u;  // never in the interface
                c.fog_color[0] = ((fog >> 16) & 255) / 255.f; c.fog_color[1] = ((fog >> 8) & 255) / 255.f; c.fog_color[2] = (fog & 255) / 255.f;
                c.fog_color[3] = ((command.instance.default_specular >> 24) & 255) / 255.f;
            }
            // The record's cull mode, as its colour batch takes it (apply_state):
            // hair grows only on the faces its mesh draws.
            c.cull_mode = native_state_buckets_[command.state_bucket].state.render[D3DRENDERSTATE_CULLMODE];
            c.motion = motion ? 1u : 0u;
            std::copy(std::begin(command.instance.emissive), std::end(command.instance.emissive), c.emissive);
#if EID3D11_FUR_ARMOUR
            if (item.armour) { const auto bits = material_strand_classes(); std::copy(bits.begin(), bits.end(), c.strand_classes); }
#endif
            if (!item.armour && (item.classes || item.classes12)) { const auto bytes = material_coat_classes(); std::copy(bytes.begin(), bytes.end(), c.coat_classes); }
            // LOD pixel radii at 4K-relative scale. User anchors (2026-10-29): the menu
            // view is a close-up (full detail); the max gameplay zoom-out is the lowest
            // strand level, never mesh only. Route10 put the menu tiger near 150 px and
            // the menu heads below ~30 px, the zoom-32 gameplay camera at ~2.5x smaller
            // (inference from those runs; re-check with the measured cost route).
            // Hair (head radius) full at 22 px, none below 3; coat (creature radius)
            // full at 120 px, none below 15.
            const float scale = viewport.Height / 2160.f;
            c.body_radius = profile.radius;
            c.lod_min = (item.kind == 1 ? 3.f : 15.f) * scale;
            c.lod_full = (item.kind == 1 ? 22.f : 120.f) * scale;
            c.interface_record = scene_composited_ ? 1.f : 0.f;
            // CPU LOD selection for creature coats (the per-unit cost floor: the
            // shell and fin vertex stages run for every triangle and layer and
            // only then drop by the GPU's LOD). The creature's screen radius
            // from its pose root (raised by half the radius toward the body)
            // and the frame's world clip, raised by a margin so it never falls
            // below the GPU's own measure: below no-detail size nothing is
            // drawn, else the shell draw takes at most the layers the GPU can
            // keep; the GPU still picks the exact count, so the look stays.
            // World flushes only (an interface figure is a close-up).
            float pixels = FLT_MAX;
            if (item.kind == 0 && !item.armour && !scene_composited_ && command.pose_slot < native_pose_slots_.size()) {
                const auto& root = native_pose_slots_[command.pose_slot].value.root_to_world;
                const auto& m = native_world_clip_;
                const float p[3]{root[3], root[7], root[11] + profile.radius * .5f};
                const float w = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15];
                pixels = w > 1e-4f ? 1.25f * profile.radius * std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]) / w * .5f * viewport.Width : 0.f;
            }
            const float lod = std::clamp((pixels - c.lod_min) / (std::max)(c.lod_full - c.lod_min, 1.f), 0.f, 1.f);
            item.instances = pixels < c.lod_min * .5f ? 0u :
                (std::min)(c.shells, static_cast<UINT>(std::ceil(c.shells * (.3f + .7f * lod))));
            item.fins = pixels >= c.lod_min * .5f;
            if (item.strand && item.kind == 0 && pixels <= c.lod_min) continue;   // no coat strands below no-detail size
            if (item.strand && item.kind == 1) {
                // Hair: ribbons 0.35% of the head radius wide, covering the mesh four times over.
                c.density = 4.f * density_scale * strand_scale;
                c.width = .0035f; c.segments = hair_segments; c.strands_per_triangle = kHairStrandSlots;
                c.list_base = list_entries; c.args_offset = 16u * fur_strand_draws++;
                list_entries += c.triangles;   // one slot per triangle: its strands and the strands before it
            } else if (item.strand) {
                // A strand every seventh of the coat length.
                const float spacing = .17f * (std::max)(coat * length_scale, 1e-4f);
                c.density = density_scale * strand_scale / (spacing * spacing);
                c.width = .1f; c.segments = fur_segments; c.strands_per_triangle = kFurStrandSlots;
                c.list_base = list_entries; c.args_offset = 16u * fur_strand_draws++;
                list_entries += c.triangles;
            }
        }
        // Initial indirect arguments: one strip per strand, no strands yet
        // (furStrandCountCS writes the LOD's strip length and adds the strands).
        // (At least one argument slot: every draw runs the count pass, which binds it.)
        const UINT arg_slots = (std::max)(fur_strand_draws, 1u);
        std::vector<UINT> args(std::size_t(arg_slots) * 4u, 0u);
        for (const auto& item : items)
            if (item.c.strands_per_triangle) args[item.c.args_offset / 4u] = 2u * (item.c.segments + 1u);
        // The order pass's table (furStrandOrderCS, one group per strand draw):
        // each draw's list base, triangles, slots and argument offset, after
        // the nodes in the node buffer; every draw's constants name its start.
        const UINT order_base = static_cast<UINT>(fur.node_upload.size());
        for (auto& item : items) {
            item.c.order_base = order_base;
            if (!item.c.strands_per_triangle) continue;
            const UINT entry[4]{item.c.list_base, item.c.triangles, item.c.strands_per_triangle, item.c.args_offset};
            FurNodeGpu packed; std::memcpy(&packed, entry, sizeof(packed));
            fur.node_upload.push_back(packed);
        }
        const UINT order_groups = static_cast<UINT>(fur.node_upload.size()) - order_base;
        const UINT node_count = static_cast<UINT>(fur.node_upload.size());

        if (d3d12_) {
            // ---- D3D12: the same passes through the executor (its slot
            // model, barriers and hazard checks), drawn into the world target.
            const auto report12 = [&](HRESULT hr, const char* what) {
                if (FAILED(hr)) d3d12_->omit(what, true);
                else if (hr == S_FALSE) d3d12_->omit("fur (pipeline not ready)", true);
                return hr == S_OK;
            };
            const D3D12Buffer* no_buffer = nullptr;
            if (FAILED(native_d3d12_buffer(fur.nodes12, UINT64(node_count) * sizeof(FurNodeGpu), sizeof(FurNodeGpu), 0)) ||
                FAILED(d3d12_->write_buffer(*fur.nodes12, 0, fur.node_upload.data(), UINT64(node_count) * sizeof(FurNodeGpu)))) {
                fur_report(fur.reported, 2, "fur node buffer unavailable (D3D12)", d3d12_); return;
            }
            profiler_.add_upload(node_count * sizeof(FurNodeGpu));
            if (FAILED(native_d3d12_buffer(fur.list12, UINT64((std::max)(list_entries, 1u)) * 16u, 16u, kD3D12BufferUnordered)) ||
                FAILED(native_d3d12_buffer(fur.args12, UINT64(arg_slots) * 16u, 0, kD3D12BufferUnordered | kD3D12BufferIndirect)) ||
                FAILED(d3d12_->write_buffer(*fur.args12, 0, args.data(), UINT64(args.size()) * sizeof(UINT)))) {
                fur_report(fur.reported, 5, "fur strand list or arguments unavailable (D3D12)", d3d12_); return;
            }
            const auto page12 = [&](const Item& item) -> const D3D12Buffer* {
                const auto& command = native_instance_records_[item.record].command;
                const D3D12Buffer* page = command.geometry_page < native_geometry_pages_.size() ?
                    native_geometry_pages_[command.geometry_page].d3d12.get() : nullptr;
                if (!page) fur_report(fur.reported, 3, "fur: record geometry page unavailable (D3D12)", d3d12_);
                return page;
            };
            const auto& programs = fur.programs12;
            d3d12_->set_resource(15, native12_.world_states.get());
            d3d12_->set_resource(96, fur.nodes12.get());
            {
                // Strand draws: their strand counts.
                transition_profile_pass("fur_strand_count");
                d3d12_->set_unordered(0, fur.list12.get()); d3d12_->set_unordered(1, fur.args12.get());
                for (const auto& item : items) {
                    if (!item.c.strands_per_triangle) continue;
                    const D3D12Buffer* page = page12(item);
                    if (!page) continue;
                    d3d12_->set_resource(1, page);
                    d3d12_->set_resource(98, item.classes12);
                    d3d12_->set_constants(12, &item.c, sizeof(item.c));
                    const UINT groups = (item.c.triangles + 63u) / 64u;
                    if (!report12(d3d12_->dispatch(programs[fur_count_cs], groups, 1, 1), "fur strand counts (dispatch failed)"))
                        continue;
                }
                // Every strand draw's list in triangle order: a stable blend order (furStrandOrderCS).
                if (order_groups)
                    report12(d3d12_->dispatch(programs[fur_order_cs], order_groups, 1, 1), "fur strand order (dispatch failed)");
                d3d12_->set_unordered(0, no_buffer); d3d12_->set_unordered(1, no_buffer);
                d3d12_->set_resource(97, fur.list12.get());
            }
            // The world colour target alone (the colour pass may have bound
            // the shadow history and AO shares beside it); an interface flush
            // keeps the target its colour batches drew into. With a temporal
            // upscaler the object motion targets beside it, as on D3D11: the
            // motion variants, b11 and last frame's world vertices (t46).
            // On a guide frame shells and fins also write the guide targets 5-7.
            const bool guides = !interface12 && guide_frame_d3d12();
            // Slot 3: the ambient share while AO runs (bind_world_targets_d3d12's rule).
            D3D12Texture* const ambient = !interface12 && !hit_test_active_ && !scene_composited_ && ao12_.frame == native_frame_index_ ?
                ao12_.ambient.get() : nullptr;
            const auto bind_fur_targets = [&](bool with_guides) {
                auto& up = upscale12_;
                D3D12Texture* const targets[8]{world_d3d12_.get(), motion ? up.object_motion.get() : nullptr,
                    motion ? up.object_depth.get() : nullptr, ambient, nullptr,
                    up.guide_normal.get(), up.guide_diffuse.get(), up.guide_specular.get()};
                if (with_guides) d3d12_->set_targets(targets, 8, world_d3d12_.get());
                else if (motion || ambient) d3d12_->set_targets(targets, ambient ? 4 : 3, world_d3d12_.get());
                else if (!interface12) d3d12_->set_target(world_d3d12_.get(), !hit_test_active_);   // the hit-test target: no world role
            };
            bind_fur_targets(guides && shells_and_fins);
            if (motion) {
                auto& up = upscale12_;
                d3d12_->set_constants(11, up.motion_constants.data(), UINT(sizeof(up.motion_constants)));
                d3d12_->set_resource(46, up.previous_world.get());
            }
            const bool coat_guides = guides && shells_and_fins;
            const ShaderProgram& shell_ps = programs[coat_guides ? fur_shell_guide_ps : motion ? fur_shell_motion_ps : fur_shell_ps];
            const ShaderProgram& fin_ps = programs[coat_guides ? fur_fin_guide_ps : motion ? fur_fin_motion_ps : fur_fin_ps];
            const ShaderProgram& strand_ps = programs[motion ? fur_strand_motion_ps : fur_strand_ps];
            d3d12_->set_sampler(9, world_texture_sampler(D3DTFN_LINEAR, D3DTFG_LINEAR, D3DTFP_LINEAR,
                D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, true, 1u << configured_integer(debug_overlay_.config(), "anisotropy", 3)).description);
            D3D12NativeState opaque;
            opaque.raster = fur_raster_desc(); opaque.depth = fur_depth_desc(true);
            const UINT motion_blend = motion ? D3D12NativeState::kCustomBlendMotionTargets | D3D12NativeState::kCustomTarget3AsColor : 0u;
            opaque.custom_blend.custom = motion_blend;
            D3D12NativeState blended = opaque;
            blended.depth = fur_depth_desc(false);
            blended.custom_blend.custom = D3D12NativeState::kCustomBlendOver | motion_blend;
            blended.custom_blend.source = D3D11_BLEND_SRC_ALPHA; blended.custom_blend.destination = D3D11_BLEND_INV_SRC_ALPHA;
            blended.custom_blend.source_alpha = D3D11_BLEND_ZERO; blended.custom_blend.destination_alpha = D3D11_BLEND_ONE;
            D3D12NativeState coat = opaque;
            if (coat_guides) coat.custom_blend.custom |= D3D12NativeState::kCustomGuideTargetsOpaque;
            transition_profile_pass(shells_and_fins ? "fur_shells" : "fur_undercoat");
            for (const auto& item : items) {
                if (!item.instances) continue;
                const D3D12Buffer* page = page12(item);
                if (!page) continue;
                d3d12_->set_resource(1, page);
                d3d12_->set_resource(98, item.classes12);
                d3d12_->set_constants(12, &item.c, sizeof(item.c));
                if (!report12(d3d12_->draw_instanced(programs[fur_shell_vs], shell_ps, coat, item.clipped ? &item.scissor : nullptr,
                        item.c.triangles * 3u, item.instances, false), "fur shells (draw failed)")) continue;
                profiler_.add_draw(std::uint64_t(item.c.triangles) * item.instances, 1); profiler_.add_batch();
            }
            if (shells_and_fins) {
                transition_profile_pass("fur_fins");
                for (const auto& item : items) {
                    if (item.strand || !item.fins) continue;
                    const D3D12Buffer* page = page12(item);
                    if (!page) continue;
                    d3d12_->set_resource(1, page);
                    d3d12_->set_resource(98, item.classes12);
                    d3d12_->set_constants(12, &item.c, sizeof(item.c));
                    if (!report12(d3d12_->draw_instanced(programs[fur_fin_vs], fin_ps, coat, item.clipped ? &item.scissor : nullptr, 18u, item.c.triangles, false),
                            "fur fins (draw failed)")) continue;
                    profiler_.add_draw(std::uint64_t(item.c.triangles) * 6u, 1); profiler_.add_batch();
                }
            }
            if (strands) {
                if (coat_guides) bind_fur_targets(false);
                transition_profile_pass("fur_strands");
                for (UINT kind = 0; kind < 2; ++kind)
                    for (const auto& item : items) {
                        if (item.kind != kind || !item.c.strands_per_triangle) continue;
                        const D3D12Buffer* page = page12(item);
                        if (!page) continue;
                        d3d12_->set_resource(1, page);
                        d3d12_->set_resource(98, item.classes12);
                        d3d12_->set_constants(12, &item.c, sizeof(item.c));
                        if (!report12(d3d12_->draw_indirect(programs[kind ? fur_hair_strand_vs : fur_strand_vs], strand_ps, blended, item.clipped ? &item.scissor : nullptr, *fur.args12,
                                item.c.args_offset, nullptr, nullptr, true), "fur strands (draw failed)")) continue;
                        profiler_.add_draw(std::uint64_t(item.c.triangles), 1);
                        profiler_.add_batch();
                    }
                // As on D3D11: blended hair strands do not write depth.
                // Publish their outer hull for later depth consumers.
                transition_profile_pass("fur_depth_hull");
                if (!interface12) d3d12_->set_target(world_d3d12_.get(), !hit_test_active_);
                D3D12NativeState hull_state = opaque;
                hull_state.custom_blend.custom = D3D12NativeState::kCustomBlendOver;
                hull_state.custom_blend.write_mask = 0;
                // rt_ray_reconstruction: the hull writes the hair's guides
                // (furHullGuidePS), the colour and motion targets masked.
                const bool hull_guides = guides;
                D3D12NativeState guide_state = hull_state;
                guide_state.custom_blend.custom |= D3D12NativeState::kCustomGuideTargetsOpaque;
                if (hull_guides) bind_world_targets_d3d12(world_history_bound12_, false, true);
                // Fur armour: the guides from its strands (depth tested, not
                // written), so only the fur trim takes them.
                D3D12NativeState strand_guide_state = guide_state;
                strand_guide_state.depth = blended.depth;
                if (guides) for (const auto& item : items) {
                    if (item.kind != 0 || !item.c.strands_per_triangle) continue;
                    const D3D12Buffer* page = page12(item);
                    if (!page) continue;
                    d3d12_->set_resource(1, page);
                    d3d12_->set_resource(98, item.classes12);
                    d3d12_->set_constants(12, &item.c, sizeof(item.c));
                    if (!report12(d3d12_->draw_indirect(programs[fur_strand_vs], programs[fur_strand_guide_ps], strand_guide_state,
                            item.clipped ? &item.scissor : nullptr, *fur.args12, item.c.args_offset, nullptr, nullptr, true),
                            "fur strand guides (draw failed)")) continue;
                    d3d12_->count("fur armour strands with their Ray Reconstruction guides");
                    profiler_.add_draw(std::uint64_t(item.c.triangles), 1); profiler_.add_batch();
                }
                for (const auto& item : items) {
                    if (item.kind != 1 || !item.c.strands_per_triangle) continue;
                    const D3D12Buffer* page = page12(item);
                    if (!page) continue;
                    FurDrawConstants hull = item.c; hull.depth_hull = 1;
                    d3d12_->set_resource(1, page);
                    d3d12_->set_constants(12, &hull, sizeof(hull));
                    HRESULT drawn = hull_guides ? d3d12_->draw_instanced(programs[fur_shell_vs], programs[fur_hull_guide_ps], guide_state,
                        item.clipped ? &item.scissor : nullptr, hull.triangles * 3u, 1, false) : S_FALSE;
                    if (hull_guides && drawn == S_OK) d3d12_->count("fur hair hulls with their Ray Reconstruction guides");
                    if (drawn == S_FALSE) {
                        // No guide frame, or the guide pipeline is not built yet:
                        // the depth hull alone (counted on a guide frame).
                        if (hull_guides) {
                            d3d12_->set_target(world_d3d12_.get(), !hit_test_active_);
                            d3d12_->count("fur hair hulls without Ray Reconstruction guides (pipeline not ready)");
                        }
                        drawn = d3d12_->draw_instanced(programs[fur_shell_vs], ShaderProgram{}, hull_state,
                            item.clipped ? &item.scissor : nullptr, hull.triangles * 3u, 1, false);
                        if (hull_guides) bind_world_targets_d3d12(world_history_bound12_, false, true);
                    }
                    if (!report12(drawn, "fur hair depth hull (draw failed)")) continue;
                    profiler_.add_draw(hull.triangles, 1); profiler_.add_batch();
                }
            }
            d3d12_->set_resource(1, no_buffer); d3d12_->set_resource(15, no_buffer);
            d3d12_->set_resource(96, no_buffer); d3d12_->set_resource(97, no_buffer);
            d3d12_->set_resource(98, static_cast<const D3D12Texture*>(nullptr));
            if (motion) {
                // b11 is also the ground cover and critter frame slot: zero after (as flush_native_d3d12).
                const std::array<float, 20> zero{};
                d3d12_->set_constants(11, zero.data(), UINT(sizeof(zero)));
                d3d12_->set_resource(46, no_buffer);
            }
            if (!interface12) bind_world_targets_d3d12();
            return;
        }

        // ---- D3D11.
        const auto sampling = world_texture_sampler(D3DTFN_LINEAR, D3DTFG_LINEAR, D3DTFP_LINEAR,
            D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, true, 1u << configured_integer(debug_overlay_.config(), "anisotropy", 3));
        auto& sampler = sampler_states_[sampling.key];
        if (!sampler && FAILED(device_->CreateSamplerState(&sampling.description, &sampler))) return fail("fur material sampler unavailable");
        fur.sampler = sampler;
        const auto structured = [&](UINT count, UINT stride, UINT bind, UINT cpu, D3D11_USAGE usage, ComPtr<ID3D11Buffer>& buffer,
                                    ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11UnorderedAccessView>* uav) {
            D3D11_BUFFER_DESC description{}; description.ByteWidth = count * stride; description.Usage = usage;
            description.BindFlags = bind; description.CPUAccessFlags = cpu;
            description.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; description.StructureByteStride = stride;
            buffer.Reset(); srv.Reset(); if (uav) uav->Reset();
            D3D11_SHADER_RESOURCE_VIEW_DESC view{}; view.Format = DXGI_FORMAT_UNKNOWN;
            view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; view.Buffer.NumElements = count;
            HRESULT hr = device_->CreateBuffer(&description, nullptr, &buffer);
            if (SUCCEEDED(hr)) hr = device_->CreateShaderResourceView(buffer.Get(), &view, &srv);
            if (SUCCEEDED(hr) && uav) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC access{}; access.Format = DXGI_FORMAT_UNKNOWN;
                access.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; access.Buffer.NumElements = count;
                hr = device_->CreateUnorderedAccessView(buffer.Get(), &access, uav->GetAddressOf());
            }
            return hr;
        };
        if (node_count > fur.node_capacity) {
            const UINT capacity = (std::max)(node_count, fur.node_capacity * 2u);
            if (FAILED(structured(capacity, sizeof(FurNodeGpu), D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE,
                    D3D11_USAGE_DYNAMIC, fur.nodes, fur.nodes_srv, nullptr))) {
                fur.node_capacity = 0; fur_report(fur.reported, 2, "fur node buffer unavailable", d3d12_); return;
            }
            fur.node_capacity = capacity;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(fur.nodes.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        std::memcpy(mapped.pData, fur.node_upload.data(), node_count * sizeof(FurNodeGpu));
        context_->Unmap(fur.nodes.Get(), 0);
        profiler_.add_upload(node_count * sizeof(FurNodeGpu));

        // Strand list (one slot per strand draw's triangle; at least one) and arguments, sized by demand.
        {
            if ((std::max)(list_entries, 1u) > fur.list_capacity) {
                const UINT capacity = (std::max)((std::max)(list_entries, 1u), fur.list_capacity + fur.list_capacity / 2u);
                if (FAILED(structured(capacity, 16, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_USAGE_DEFAULT,
                        fur.list, fur.list_srv, &fur.list_uav))) {
                    fur.list_capacity = 0; fur_report(fur.reported, 5, "fur strand list unavailable", d3d12_); return;
                }
                fur.list_capacity = capacity;
            }
            if (arg_slots > fur.args_capacity) {
                const UINT capacity = (std::max)(arg_slots, 8u);
                D3D11_BUFFER_DESC description{}; description.ByteWidth = capacity * 16u; description.Usage = D3D11_USAGE_DEFAULT;
                description.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
                description.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
                D3D11_UNORDERED_ACCESS_VIEW_DESC access{}; access.Format = DXGI_FORMAT_R32_TYPELESS;
                access.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; access.Buffer.NumElements = capacity * 4u;
                access.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
                fur.args.Reset(); fur.args_uav.Reset(); fur.args_capacity = 0;
                if (FAILED(device_->CreateBuffer(&description, nullptr, &fur.args)) ||
                    FAILED(device_->CreateUnorderedAccessView(fur.args.Get(), &access, &fur.args_uav))) {
                    fur_report(fur.reported, 6, "fur strand arguments unavailable", d3d12_); return;
                }
                fur.args_capacity = capacity;
            }
            const D3D11_BOX box{0, 0, 0, arg_slots * 16u, 1, 1};
            context_->UpdateSubresource(fur.args.Get(), 0, &box, args.data(), 0, 0);
        }

        // Previous pipeline state, restored at the end.
        ComPtr<ID3D11BlendState> old_blend; float old_factor[4]{}; UINT old_mask = 0;
        ComPtr<ID3D11DepthStencilState> old_depth; UINT old_stencil = 0;
        ComPtr<ID3D11RasterizerState> old_raster;
        ComPtr<ID3D11VertexShader> old_vs; ComPtr<ID3D11PixelShader> old_ps;
        context_->OMGetBlendState(&old_blend, old_factor, &old_mask);
        context_->OMGetDepthStencilState(&old_depth, &old_stencil);
        context_->RSGetState(&old_raster);
        UINT old_scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE; D3D11_RECT old_scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        context_->RSGetScissorRects(&old_scissor_count, old_scissors);
        const auto clip = [&](const Item& item) {
            if (!item.clipped) { context_->RSSetState(fur.raster.Get()); return; }
            context_->RSSetState(fur.raster_clip.Get()); context_->RSSetScissorRects(1, &item.scissor);
        };
        context_->VSGetShader(&old_vs, nullptr, nullptr); context_->PSGetShader(&old_ps, nullptr, nullptr);

        const auto set_constants = [&](const FurDrawConstants& c) {
            if (FAILED(context_->Map(fur.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
            std::memcpy(mapped.pData, &c, sizeof(c)); context_->Unmap(fur.constants.Get(), 0); return true;
        };
        const auto record_views = [&](const Item& item, ID3D11ShaderResourceView*& page, ID3D11ShaderResourceView*& texture,
                                      ID3D11ShaderResourceView*& texture_array) {
            const auto& command = native_instance_records_[item.record].command;
            page = native_geometry_page_srv(command.geometry_page);
            const auto& bucket = native_state_buckets_[command.state_bucket];
            texture = bucket.texture_array ? nullptr : bucket.texture_srv.Get();
            texture_array = bucket.texture_array ? bucket.texture_srv.Get() : nullptr;
            if (!page || !bucket.texture_srv) { fur_report(fur.reported, 3, "fur: record geometry page or texture unavailable", d3d12_); return false; }
            return true;
        };

        // The world states were the build pass's UAV (u6); they are read as t15.
        ID3D11UnorderedAccessView* no_uavs[2]{};
        context_->CSSetUnorderedAccessViews(6, 1, no_uavs, nullptr);
        ID3D11ShaderResourceView* none = nullptr;

        // The strand counts of the strand draws (compute), before any draw
        // reads the list.
        {
            transition_profile_pass("fur_strand_count");
            context_->CSSetShader(fur.count_cs.Get(), nullptr, 0);
            context_->CSSetConstantBuffers(12, 1, fur.constants.GetAddressOf());
            context_->CSSetShaderResources(8, 1, native_world_vertex_srv_.GetAddressOf());
            context_->CSSetShaderResources(15, 1, native_world_state_srv_.GetAddressOf());
            context_->CSSetShaderResources(96, 1, fur.nodes_srv.GetAddressOf());
            // The frame values (t127: loadNativeInstance's terrain clock).
            ID3D11ShaderResourceView* frame = native_terrain_frame_srv_.Get();
            context_->CSSetShaderResources(PointShadowTextureLayout::terrain_frame_srv, 1, &frame);
            ID3D11UnorderedAccessView* uavs[2]{fur.list_uav.Get(), fur.args_uav.Get()};
            context_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            for (const auto& item : items) {
                if (!item.c.strands_per_triangle) continue;
                ID3D11ShaderResourceView *page, *texture, *texture_array;
                if (!record_views(item, page, texture, texture_array) || !set_constants(item.c)) continue;
                context_->CSSetShaderResources(1, 1, &page);
                context_->CSSetShaderResources(98, 1, &item.classes);
                context_->CSSetShader(fur.count_cs.Get(), nullptr, 0);
                context_->Dispatch((item.c.triangles + 63u) / 64u, 1, 1);
            }
            // Every strand draw's list in triangle order: a stable blend order (furStrandOrderCS).
            if (order_groups) {
                context_->CSSetShader(fur.order_cs.Get(), nullptr, 0);
                context_->Dispatch(order_groups, 1, 1);
            }
            context_->CSSetUnorderedAccessViews(0, 2, no_uavs, nullptr);
            context_->CSSetShaderResources(1, 1, &none); context_->CSSetShaderResources(8, 1, &none);
            context_->CSSetShaderResources(15, 1, &none); context_->CSSetShaderResources(96, 1, &none);
            context_->CSSetShaderResources(98, 1, &none);
            context_->CSSetShaderResources(PointShadowTextureLayout::terrain_frame_srv, 1, &none);
            ID3D11Buffer* no_buffer = nullptr; context_->CSSetConstantBuffers(12, 1, &no_buffer);
            context_->CSSetShader(nullptr, nullptr, 0);
        }

        // With DLSS the opaque layers and the denser strand pixels also write
        // the object motion targets (scene_composite.h cameraMotionPS).
        // The ambient share beside them (slot 3) while AO runs, as world batches.
        const bool write_ambient = ao_ambient_rtv_ && !scene_composited_ && rtv_.Get() == scene_composite_.target();
        ao_ambient_written_ |= write_ambient;
        ID3D11RenderTargetView* const fur_targets[4]{rtv_.Get(), motion ? scene_composite_.object_motion_target() : nullptr,
            motion ? scene_composite_.object_depth_target() : nullptr, write_ambient ? ao_ambient_rtv_.Get() : nullptr};
        context_->OMSetRenderTargets(4, fur_targets, dsv_.Get());
        if (motion) {
            context_->VSSetShaderResources(46, 1, dlss_previous_world_srv_.GetAddressOf());
            context_->VSSetConstantBuffers(11, 1, dlss_motion_constants_.GetAddressOf());
            context_->PSSetConstantBuffers(11, 1, dlss_motion_constants_.GetAddressOf());
        }
        context_->IASetInputLayout(nullptr); context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->RSSetState(fur.raster.Get());
        context_->VSSetShaderResources(15, 1, native_world_state_srv_.GetAddressOf());
        context_->VSSetShaderResources(96, 1, fur.nodes_srv.GetAddressOf());
        context_->VSSetShaderResources(97, 1, fur.list_srv.GetAddressOf());
        context_->VSSetConstantBuffers(12, 1, fur.constants.GetAddressOf());
        context_->PSSetConstantBuffers(12, 1, fur.constants.GetAddressOf());
        context_->PSSetSamplers(9, 1, fur.sampler.GetAddressOf());

        // Opaque layers first: shells (fur records in both modes, hair in mode
        // 1), then mode 1's silhouette fins.
        context_->OMSetBlendState((motion ? fur.opaque_motion : fur.opaque).Get(), nullptr, 0xffffffffu);
        context_->OMSetDepthStencilState(fur.depth_write.Get(), 0);
        transition_profile_pass(shells_and_fins ? "fur_shells" : "fur_undercoat");
        context_->VSSetShader(fur.shell_vs.Get(), nullptr, 0); context_->PSSetShader((motion ? fur.shell_motion_ps : fur.shell_ps).Get(), nullptr, 0);
        for (const auto& item : items) {
            if (!item.instances) continue;
            ID3D11ShaderResourceView *page, *texture, *texture_array;
            if (!record_views(item, page, texture, texture_array) || !set_constants(item.c)) continue;
            context_->VSSetShaderResources(1, 1, &page);
            context_->VSSetShaderResources(98, 1, &item.classes);
            context_->PSSetShaderResources(0, 1, &texture); context_->PSSetShaderResources(6, 1, &texture_array);
            profiler_.sub_scope(item.kind ? "hair_undercoat" : "coat_shells");
            clip(item); context_->DrawInstanced(item.c.triangles * 3u, item.instances, 0, 0);
            profiler_.add_draw(std::uint64_t(item.c.triangles) * item.instances, 1); profiler_.add_batch();
            profiler_.add_sub_draw(1, std::uint64_t(item.c.triangles) * item.instances);
        }
        if (shells_and_fins) {
            transition_profile_pass("fur_fins");
            context_->VSSetShader(fur.fin_vs.Get(), nullptr, 0); context_->PSSetShader((motion ? fur.fin_motion_ps : fur.fin_ps).Get(), nullptr, 0);
            for (const auto& item : items) {
                if (item.strand || !item.fins) continue;
                ID3D11ShaderResourceView *page, *texture, *texture_array;
                if (!record_views(item, page, texture, texture_array) || !set_constants(item.c)) continue;
                context_->VSSetShaderResources(1, 1, &page);
                context_->VSSetShaderResources(98, 1, &item.classes);
                context_->PSSetShaderResources(0, 1, &texture); context_->PSSetShaderResources(6, 1, &texture_array);
                clip(item); context_->DrawInstanced(18u, item.c.triangles, 0, 0);
                profiler_.add_draw(std::uint64_t(item.c.triangles) * 6u, 1); profiler_.add_batch();
            }
        }
        if (strands) {
            // Blended strands over the coat and the hair base layer.
            transition_profile_pass("fur_strands");
            context_->OMSetBlendState((motion ? fur.blend_motion : fur.blend).Get(), nullptr, 0xffffffffu);
            context_->OMSetDepthStencilState(fur.depth_test.Get(), 0);
            context_->PSSetShader((motion ? fur.strand_motion_ps : fur.strand_ps).Get(), nullptr, 0);
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);   // one strip per strand
            // Coat strands, then hair strands, each in its own GPU sub-scope
            // and with its own strand stage (furStrandVS per kind).
            for (UINT kind = 0; kind < 2; ++kind) {
                context_->VSSetShader((kind ? fur.hair_strand_vs : fur.strand_vs).Get(), nullptr, 0);
                for (const auto& item : items) {
                    if (item.kind != kind || !item.c.strands_per_triangle) continue;
                    ID3D11ShaderResourceView *page, *texture, *texture_array;
                    if (!record_views(item, page, texture, texture_array) || !set_constants(item.c)) continue;
                    profiler_.sub_scope(kind ? "hair" : item.armour ? "armour" : "coat");
                    context_->VSSetShaderResources(1, 1, &page);
                    context_->VSSetShaderResources(98, 1, &item.classes);
                    context_->PSSetShaderResources(0, 1, &texture); context_->PSSetShaderResources(6, 1, &texture_array);
                    clip(item); context_->DrawInstancedIndirect(fur.args.Get(), item.c.args_offset);
                    profiler_.add_draw(std::uint64_t(item.c.triangles), 1);
                    profiler_.add_sub_draw(1, item.c.triangles);
                    profiler_.add_batch();
                }
            }
            context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            // Hair depth hull: the hair mesh just outside the outer strand layer
            // writes depth only, after the strands are blended. Strands write no
            // depth, so later passes that tell foreground by depth read the bed
            // behind a hair fringe: water refraction pulled the strands' colour
            // into the water (ghost hair behind the character; user, b5d8769e).
            transition_profile_pass("fur_depth_hull");
            context_->OMSetBlendState(fur.no_colour.Get(), nullptr, 0xffffffffu);
            context_->OMSetDepthStencilState(fur.depth_write.Get(), 0);
            context_->VSSetShader(fur.shell_vs.Get(), nullptr, 0); context_->PSSetShader(nullptr, nullptr, 0);
            for (const auto& item : items) {
                if (item.kind != 1 || !item.c.strands_per_triangle) continue;
                ID3D11ShaderResourceView *page, *texture, *texture_array;
                FurDrawConstants hull = item.c; hull.depth_hull = 1;
                if (!record_views(item, page, texture, texture_array) || !set_constants(hull)) continue;
                context_->VSSetShaderResources(1, 1, &page);
                clip(item); context_->DrawInstanced(item.c.triangles * 3u, 1, 0, 0);
                profiler_.add_draw(item.c.triangles, 1); profiler_.add_batch();
            }
        }
        context_->VSSetShaderResources(1, 1, &none); context_->VSSetShaderResources(15, 1, &none);
        context_->VSSetShaderResources(96, 1, &none); context_->VSSetShaderResources(97, 1, &none);
        context_->VSSetShaderResources(98, 1, &none);
        context_->PSSetShaderResources(0, 1, &none); context_->PSSetShaderResources(6, 1, &none);
        ID3D11Buffer* no_buffer = nullptr;
        context_->VSSetConstantBuffers(12, 1, &no_buffer); context_->PSSetConstantBuffers(12, 1, &no_buffer);
        if (motion) {
            context_->VSSetShaderResources(46, 1, &none);
            context_->VSSetConstantBuffers(11, 1, &no_buffer); context_->PSSetConstantBuffers(11, 1, &no_buffer);
        }
        if (motion || write_ambient) context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), dsv_.Get());
        ID3D11SamplerState* no_sampler = nullptr; context_->PSSetSamplers(9, 1, &no_sampler);
        context_->OMSetBlendState(old_blend.Get(), old_factor, old_mask);
        context_->OMSetDepthStencilState(old_depth.Get(), old_stencil);
        context_->RSSetState(old_raster.Get()); context_->RSSetScissorRects(old_scissor_count, old_scissors);
        context_->VSSetShader(old_vs.Get(), nullptr, 0); context_->PSSetShader(old_ps.Get(), nullptr, 0);
    } catch (const std::bad_alloc&) {
        if (fur_) fur_report(fur_->reported, 4, "fur: out of memory", d3d12_);
    }
}

}  // namespace owned
