# ddraw.dll and the shader table generator, incremental (nmake, run by
# build-local-x86.cmd from the repo root in its x86 toolchain shell).
# One object per source: the DLL's (/O2) in build\x86\Release\obj, the
# generator's (/Od) in build\x86\Release\shader_embed_obj. An object
# recompiles when its source, any header it included last time (deps.mak,
# written by build-local-x86.cmd from cl /sourceDependencies) or this file
# (flags and lists) is newer; out-of-date sources of one folder compile in one
# cl /MP call. Each binary links only when one of its inputs changed.
# EID3D11_COMMIT comes from build-local-x86.cmd: only build_version.obj takes
# it (BUILD_STAMP changes only with the commit), so a new commit recompiles
# one file and relinks.

R = build\x86\Release
O = $(R)\obj
E = $(R)\shader_embed_obj
DLL = $(R)\ddraw.dll
EMBED = $(R)\shader_embed.exe
BUILD_STAMP = $(R)\build_commit.txt
SHADER_RES = $(R)\eid3d11_shaders.res
CAMP_RES = $(R)\eid3d11_camp_art.res

DEFINES = /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DDIRECTDRAW_VERSION=0x0700 /DDIRECT3D_VERSION=0x0700
# /Gw: header constants (embedded shaders, SMAA tables) become COMDATs that
# /OPT:REF,ICF fold to one copy instead of one per renderer file (32-bit
# address space).
DLL_CFLAGS = /nologo /c /std:c++17 /O2 /Oy- /Gw /MP /EHsc /W4 /permissive- /Brepro /LD $(DEFINES) \
 /Fo$(O)\ /sourceDependencies $(O)\ /IThirdParty\imgui /IThirdParty\imgui\backends
EMBED_CFLAGS = /nologo /c /std:c++17 /Od /MP /EHsc /W4 /permissive- /Brepro $(DEFINES) /ISource \
 /Fo$(E)\ /sourceDependencies $(E)\ /IThirdParty\imgui /IThirdParty\imgui\backends

LIBS = d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib user32.lib gdi32.lib comctl32.lib bcrypt.lib pdh.lib psapi.lib ole32.lib

# The renderer sources (both binaries), OBJDIR standing for the object folder.
# Source folders: Source, ThirdParty\imgui, ThirdParty\imgui\backends,
# ThirdParty\meshoptimizer\src (inference rules below).
RENDERER_OBJS = OBJDIR\build_version.obj OBJDIR\error_report.obj \
 OBJDIR\combat_ui.obj OBJDIR\widescreen.obj OBJDIR\test_harness.obj OBJDIR\test_harness_command.obj OBJDIR\cursor_image.obj \
 OBJDIR\res_mapping.obj OBJDIR\hud_atlas_mutation.obj OBJDIR\owned_resource_store.obj OBJDIR\world_map_preview.obj OBJDIR\owned_resource_selected.obj OBJDIR\owned_asset_loader.obj \
 OBJDIR\owned_visual_evaluation.obj OBJDIR\hud_visual_publication.obj OBJDIR\character_pane_owned_text.obj OBJDIR\owned_ui_layers.obj OBJDIR\owned_terrain_front_end.obj \
 OBJDIR\owned_terrain_decode.obj OBJDIR\owned_resource_runtime.obj OBJDIR\neighbour_layout.obj OBJDIR\neighbour_maps.obj OBJDIR\native_prebuilt.obj \
 OBJDIR\neighbour_piece.obj OBJDIR\neighbour_piece_wire.obj OBJDIR\neighbour_client.obj OBJDIR\ground_cover_neighbour.obj \
 OBJDIR\owned_terrain_views.obj OBJDIR\retained_static_scene.obj OBJDIR\retained_static_submission.obj OBJDIR\renderer.obj OBJDIR\renderer_device.obj \
 OBJDIR\renderer_frame.obj OBJDIR\renderer_native_queue.obj OBJDIR\renderer_surfaces.obj OBJDIR\renderer_shadows.obj OBJDIR\renderer_static_set.obj \
 OBJDIR\renderer_terrain.obj OBJDIR\renderer_flush.obj OBJDIR\renderer_ui.obj OBJDIR\renderer_native_d3d12.obj OBJDIR\renderer_diagnostics.obj OBJDIR\renderer_game.obj \
 OBJDIR\x64_remote_link.obj OBJDIR\renderer_neighbour_maps.obj OBJDIR\renderer_landscape_keep.obj OBJDIR\renderer_world_map_preview.obj \
 OBJDIR\renderer_liquid.obj OBJDIR\renderer_ambient_particles.obj OBJDIR\renderer_fire_burn.obj OBJDIR\renderer_wind_trails.obj OBJDIR\renderer_precipitation.obj OBJDIR\renderer_ground_cover.obj \
 OBJDIR\renderer_critters.obj OBJDIR\renderer_fur.obj OBJDIR\renderer_point_shadows.obj OBJDIR\renderer_occlusion.obj OBJDIR\renderer_ambient_occlusion.obj OBJDIR\renderer_fog.obj \
 OBJDIR\renderer_sky.obj OBJDIR\renderer_terrain2_cache.obj OBJDIR\renderer_terrain_face_cache.obj OBJDIR\renderer_vram_budget.obj OBJDIR\surface_upload.obj OBJDIR\render_profiler.obj \
 OBJDIR\attribution_ledger.obj OBJDIR\engine_bridge.obj OBJDIR\owned_world_prepare.obj OBJDIR\owned_world_shadows.obj OBJDIR\owned_world_consumers.obj \
 OBJDIR\owned_world_state.obj OBJDIR\camp_inventory.obj OBJDIR\res_cache_release.obj OBJDIR\addon_hook_chain.obj OBJDIR\addon_discovery.obj \
 OBJDIR\lifecycle_probe.obj OBJDIR\camera_rotation.obj OBJDIR\cursor_confinement.obj OBJDIR\game_focus.obj OBJDIR\frame_statistics.obj \
 OBJDIR\system_telemetry.obj OBJDIR\debug_overlay.obj OBJDIR\debug_overlay_config.obj OBJDIR\graphics_settings.obj OBJDIR\ui_language.obj \
 OBJDIR\imgui.obj OBJDIR\imgui_draw.obj OBJDIR\imgui_tables.obj OBJDIR\imgui_widgets.obj OBJDIR\imgui_impl_win32.obj \
 OBJDIR\imgui_impl_dx11.obj OBJDIR\renderer_static_lod.obj OBJDIR\renderer_impostors.obj OBJDIR\renderer_warmup.obj \
 OBJDIR\renderer_load_progress.obj OBJDIR\simplifier.obj OBJDIR\allocator.obj OBJDIR\retained_publication.obj OBJDIR\retained_publication_client.obj \
 OBJDIR\owned_asset_codec.obj OBJDIR\camp_icon_decode.obj OBJDIR\renderer_materials.obj

DLL_OBJS = $(O)\proxy.obj $(RENDERER_OBJS:OBJDIR=build\x86\Release\obj)
EMBED_OBJS = $(E)\shader_embed.obj $(RENDERER_OBJS:OBJDIR=build\x86\Release\shader_embed_obj)

all: $(DLL)

# Only the .cpp rules below: nmake's built-in .rc.res rule would add the
# generator's eid3d11_shaders.rc (rewritten every run) as a dependent of the
# table resource and rebuild it, and relink both binaries, every time.
.SUFFIXES:
.SUFFIXES: .cpp .obj

$(EMBED): $(EMBED_OBJS)
	link /nologo /Brepro /LARGEADDRESSAWARE /OUT:$@ $(EMBED_OBJS) $(LIBS)

$(DLL): $(DLL_OBJS) $(SHADER_RES) $(CAMP_RES) Source\ddraw.def
	link /nologo /DLL /Brepro /OPT:REF /OPT:ICF /MAP:$(R)\ddraw.map /DEF:Source\ddraw.def /OUT:$@ /IMPLIB:$(R)\ddraw.lib $(DLL_OBJS) $(SHADER_RES) $(CAMP_RES) $(LIBS)

# build-local-x86.cmd keeps eid3d11_shaders.bin (and its time) when the
# generator wrote the same table, so the resource and both links stay current.
$(SHADER_RES): $(R)\eid3d11_shaders.bin
	cd $(R) && rc /nologo /fo eid3d11_shaders.res eid3d11_shaders.rc

$(CAMP_RES): Source\camp_art.rc Assets\camp\stone-bronze-frame.png Assets\camp\ui-art-atlas-v4.png \
 Assets\camp\hammer-anvil-empty.png Assets\terrain2\masks\*.png
	rc /nologo /fo $@ Source\camp_art.rc

# The commit is a define of this one object (the embed copy reads "unknown").
$(O)\build_version.obj: Source\build_version.cpp $(BUILD_STAMP)
	cl $(DLL_CFLAGS) /D"EID3D11_BUILD_COMMIT=\"$(EID3D11_COMMIT)\"" Source\build_version.cpp

# Flag or list changes recompile everything.
$(DLL_OBJS) $(EMBED_OBJS): build-local-x86.mak

{Source}.cpp{$(O)}.obj::
	cl $(DLL_CFLAGS) $<
{ThirdParty\imgui}.cpp{$(O)}.obj::
	cl $(DLL_CFLAGS) $<
{ThirdParty\imgui\backends}.cpp{$(O)}.obj::
	cl $(DLL_CFLAGS) $<
{ThirdParty\meshoptimizer\src}.cpp{$(O)}.obj::
	cl $(DLL_CFLAGS) $<
{Tools}.cpp{$(E)}.obj::
	cl $(EMBED_CFLAGS) $<
{Source}.cpp{$(E)}.obj::
	cl $(EMBED_CFLAGS) $<
{ThirdParty\imgui}.cpp{$(E)}.obj::
	cl $(EMBED_CFLAGS) $<
{ThirdParty\imgui\backends}.cpp{$(E)}.obj::
	cl $(EMBED_CFLAGS) $<
{ThirdParty\meshoptimizer\src}.cpp{$(E)}.obj::
	cl $(EMBED_CFLAGS) $<

!if exist($(R)\deps.mak)
!include $(R)\deps.mak
!endif
