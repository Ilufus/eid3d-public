# x64 render host, incremental (nmake, run by Host\build.cmd from the repo root).
# One object per source in build\x64-host\obj; an object recompiles when its
# source, any header it included last time (obj\deps.mak, written by build.cmd
# from cl /sourceDependencies) or this file is newer. Out-of-date sources of one
# folder compile in one cl /MP call; the exe links when any object changed.
# DLSS_SDK comes from build.cmd.

O = build\x64-host\obj
EXE = build\x64-host\eid3d11_x64_host.exe

CFLAGS = /nologo /c /std:c++17 /O2 /MP /EHsc /W4 /permissive- /Brepro /DWIN32_LEAN_AND_MEAN /DNOMINMAX \
 /DDIRECTDRAW_VERSION=0x0700 /DDIRECT3D_VERSION=0x0700 /ISource /IThirdParty\imgui /IThirdParty\imgui\backends \
 /Fo$(O)\ /sourceDependencies $(O)\ /I"$(DLSS_SDK)\include" /I"$(FFX_SDK)\api\include" /I"$(FFX_SDK)\framegeneration\include" /I"$(FFX_SDK)\upscalers\include" /I"$(NVAPI_SDK)"

LIBS = d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib user32.lib gdi32.lib comctl32.lib ole32.lib pdh.lib psapi.lib \
 winmm.lib bcrypt.lib advapi32.lib dbghelp.lib d3d12.lib delayimp.lib "$(DLSS_SDK)\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" \
 "$(FFX_SDK)\signedbin\amd_fidelityfx_loader_dx12.lib" "$(NVAPI_SDK)\amd64\nvapi64.lib" \
 /DELAYLOAD:d3d12.dll /DELAYLOAD:dbghelp.dll /DELAYLOAD:amd_fidelityfx_loader_dx12.dll
# d3d12.dll loads only when the D3D12 core runs (EI_RENDERER_X64_D3D12_CORE=1),
# dbghelp.dll only for a crash minidump: the default modes load the modules
# they did before. amd_fidelityfx_loader_dx12.dll loads only for FSR frame
# generation or FSR upscaling (FsrFrameGeneration/FsrUpscaler::available check the DLLs first).

HOST_OBJS = $(O)\host.obj $(O)\remote_host.obj $(O)\host_bridge.obj $(O)\core_host.obj $(O)\core_world.obj $(O)\dlss.obj $(O)\retained_replica.obj $(O)\core_camp.obj $(O)\reflex.obj

# The native D3D12 backend (bring-up behind EI_RENDERER_X64_D3D12_CORE=1).
D3D12_OBJS = $(O)\d3d12_core.obj $(O)\d3d12_rings.obj $(O)\d3d12_timestamps.obj $(O)\d3d12_pipelines.obj \
 $(O)\d3d12_barriers.obj $(O)\d3d12_presenter.obj $(O)\d3d12_pacer.obj $(O)\d3d12_fsr_fg.obj $(O)\d3d12_bringup.obj $(O)\d3d12_frame.obj $(O)\d3d12_memory.obj

# The neighbour map stream is the renderer's own source (one tree, two builds):
# these compile into the DLL too.
SHARED_OBJS = $(O)\owned_resource_store.obj $(O)\owned_asset_loader.obj $(O)\owned_terrain_front_end.obj \
 $(O)\owned_terrain_decode.obj $(O)\owned_terrain_views.obj $(O)\owned_visual_evaluation.obj \
 $(O)\retained_static_scene.obj $(O)\retained_static_submission.obj $(O)\neighbour_layout.obj $(O)\neighbour_maps.obj $(O)\world_map_preview.obj \
 $(O)\neighbour_piece.obj $(O)\neighbour_piece_wire.obj $(O)\native_prebuilt.obj $(O)\ground_cover_neighbour.obj \
 $(O)\renderer_static_lod.obj $(O)\simplifier.obj $(O)\allocator.obj \
 $(O)\retained_publication.obj $(O)\owned_asset_codec.obj $(O)\camp_icon_decode.obj

# The renderer core (S2f): every Renderer file except the x86-only game halves
# (renderer_game.cpp) and the game-free files it links against. Its calls into
# x86-only code are answered by Host\host_bridge.cpp; Host\core_host.cpp holds
# the host halves and creates the idle Renderer on the host device.
CORE_OBJS = $(O)\renderer.obj $(O)\error_report.obj $(O)\renderer_ambient_occlusion.obj $(O)\renderer_ambient_particles.obj $(O)\renderer_fire_burn.obj $(O)\renderer_landscape_keep.obj \
 $(O)\renderer_critters.obj $(O)\renderer_fur.obj $(O)\renderer_device.obj $(O)\renderer_diagnostics.obj $(O)\renderer_flush.obj \
 $(O)\renderer_fog.obj $(O)\renderer_frame.obj $(O)\renderer_ground_cover.obj $(O)\renderer_impostors.obj \
 $(O)\renderer_liquid.obj $(O)\renderer_load_progress.obj $(O)\renderer_native_queue.obj \
 $(O)\renderer_neighbour_maps.obj $(O)\renderer_world_map_preview.obj $(O)\renderer_occlusion.obj $(O)\renderer_point_shadows.obj \
 $(O)\renderer_precipitation.obj $(O)\renderer_shadows.obj $(O)\renderer_sky.obj $(O)\renderer_static_set.obj \
 $(O)\renderer_surfaces.obj $(O)\renderer_terrain.obj $(O)\renderer_terrain2_cache.obj $(O)\renderer_terrain_face_cache.obj $(O)\renderer_ui.obj $(O)\renderer_native_d3d12.obj \
 $(O)\renderer_vram_budget.obj $(O)\renderer_warmup.obj $(O)\renderer_wind_trails.obj $(O)\surface_upload.obj \
 $(O)\render_profiler.obj $(O)\attribution_ledger.obj $(O)\build_version.obj $(O)\frame_statistics.obj $(O)\system_telemetry.obj \
 $(O)\debug_overlay.obj $(O)\debug_overlay_config.obj $(O)\graphics_settings.obj $(O)\ui_language.obj \
 $(O)\combat_ui.obj $(O)\cursor_image.obj $(O)\lifecycle_probe.obj $(O)\owned_resource_runtime.obj \
 $(O)\owned_resource_selected.obj $(O)\imgui.obj $(O)\imgui_draw.obj $(O)\imgui_tables.obj $(O)\imgui_widgets.obj \
 $(O)\imgui_impl_win32.obj $(O)\imgui_impl_dx11.obj $(O)\renderer_materials.obj

# The bridge's scene half (S2c): game-free, fed by the transported records.
SCENE_OBJS = $(O)\owned_world_prepare.obj $(O)\owned_world_shadows.obj $(O)\owned_world_consumers.obj \
 $(O)\owned_world_state.obj

OBJS = $(HOST_OBJS) $(D3D12_OBJS) $(SHARED_OBJS) $(CORE_OBJS) $(SCENE_OBJS)

# The shader bytecode table the DLL build made (DXBC is the same for both
# builds): the core-mode host Renderer prepares its programs from it instead
# of compiling them (build-local-x86.cmd builds the DLL first).
SHADER_RES = build\x86\Release\eid3d11_shaders.res
# The camp artwork the host Renderer draws the camp decoration with (core mode).
CAMP_RES = build\x86\Release\eid3d11_camp_art.res

# Only the .cpp rules below: nmake's built-in .rc.res rule would make the
# shader generator's eid3d11_shaders.rc (rewritten every DLL build) a
# dependent of $(SHADER_RES) and relink the host every build.
.SUFFIXES:
.SUFFIXES: .cpp .obj

all: $(EXE)

# DXIL table (Source/dxil_table.h): the renderer's program list, written by
# the x86 build's shader_embed --dxil-sources into $(DXIL) (sources, one
# rule a program in dxil.mak, dxil.rc), compiled here with dxc.exe one
# program at a time (nmake recompiles only programs whose source changed; a
# new DXC release bumps kDxilTableVersion, which renames every program) and
# linked as RCDATA. The host-only D3D12
# programs follow the same path from Host\d3d12\*.hlsl.
# DXC_DIR (from Host\build.cmd: EID3D11_DXC or the downloaded DXC 1.9.2609):
# the folder of dxc.exe, dxcompiler.dll and dxil.dll (which signs the DXIL).
DXIL = build\x64-host\dxil
DXC = $(DXC_DIR)\dxc.exe
!if !exist("$(DXC)") || !exist("$(DXC_DIR)\dxil.dll")
!error dxc.exe and dxil.dll not found in "$(DXC_DIR)": set EID3D11_DXC to the DXC 1.9.2609 bin\x64 folder
!endif
!if !exist($(DXIL)\dxil.mak)
!error $(DXIL)\dxil.mak missing: build-local-x86.cmd writes it (shader_embed --dxil-sources) before the host step
!endif
!include $(DXIL)\dxil.mak

$(EXE): $(OBJS) $(SHADER_RES) $(CAMP_RES) $(DXIL)\dxil.res $(DXIL)\d3d12_shaders.res
	link /nologo /Brepro /MAP /OUT:$@ $(OBJS) $(SHADER_RES) $(CAMP_RES) $(DXIL)\dxil.res $(DXIL)\d3d12_shaders.res $(LIBS)

$(DXIL)\dxil.res: $(DXIL)\dxil.rc $(DXIL_PROGRAMS)
	cmd /c "cd /d $(DXIL) && rc /nologo /fo dxil.res dxil.rc"

DIAG_HLSL = Host\d3d12\d3d12_diagnostic.hlsl
$(DXIL)\diag_cs.dxil: $(DIAG_HLSL) Host\host.mak
	"$(DXC)" -nologo -T cs_6_6 -E barsCS -Fo $@ $(DIAG_HLSL)
$(DXIL)\diag_vs.dxil: $(DIAG_HLSL) Host\host.mak
	"$(DXC)" -nologo -T vs_6_6 -E overlayVS -Fo $@ $(DIAG_HLSL)
$(DXIL)\diag_ps.dxil: $(DIAG_HLSL) Host\host.mak
	"$(DXC)" -nologo -T ps_6_6 -E overlayPS -Fo $@ $(DIAG_HLSL)
OVERLAY_HLSL = Host\d3d12\d3d12_overlay.hlsl
$(DXIL)\imgui_vs.dxil: $(OVERLAY_HLSL) Host\host.mak
	"$(DXC)" -nologo -T vs_6_6 -E imguiVS -Fo $@ $(OVERLAY_HLSL)
$(DXIL)\imgui_ps.dxil: $(OVERLAY_HLSL) Host\host.mak
	"$(DXC)" -nologo -T ps_6_6 -E imguiPS -Fo $@ $(OVERLAY_HLSL)
$(DXIL)\d3d12_shaders.res: Host\d3d12\d3d12_shaders.rc $(DXIL)\diag_cs.dxil $(DXIL)\diag_vs.dxil $(DXIL)\diag_ps.dxil \
  $(DXIL)\imgui_vs.dxil $(DXIL)\imgui_ps.dxil Host\d3d12\eid3d11_d3d12_pipelines.shipped.list
	rc /nologo /fo $@ Host\d3d12\d3d12_shaders.rc

# Flag or list changes recompile everything.
$(OBJS): Host\host.mak

{Host}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<
{Host\d3d12}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<
{Source}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<
{ThirdParty\meshoptimizer\src}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<
{ThirdParty\imgui}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<
{ThirdParty\imgui\backends}.cpp{$(O)}.obj::
	cl $(CFLAGS) $<

!if exist($(O)\deps.mak)
!include $(O)\deps.mak
!endif
