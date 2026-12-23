# Recast + Detour, unchanged sources (see README.txt).
add_library(recastnavigation STATIC
    Recast/Source/Recast.cpp Recast/Source/RecastAlloc.cpp Recast/Source/RecastArea.cpp Recast/Source/RecastAssert.cpp
    Recast/Source/RecastContour.cpp Recast/Source/RecastFilter.cpp Recast/Source/RecastLayers.cpp Recast/Source/RecastMesh.cpp
    Recast/Source/RecastMeshDetail.cpp Recast/Source/RecastRasterization.cpp Recast/Source/RecastRegion.cpp
    Detour/Source/DetourAlloc.cpp Detour/Source/DetourAssert.cpp Detour/Source/DetourCommon.cpp Detour/Source/DetourNavMesh.cpp
    Detour/Source/DetourNavMeshBuilder.cpp Detour/Source/DetourNavMeshQuery.cpp Detour/Source/DetourNode.cpp)
target_include_directories(recastnavigation PUBLIC Recast/Include Detour/Include)
# 64-bit polygon references (16 salt / 28 tile / 20 polygon bits), as DotRecast's: Rasa.NET's meshes of many tiles hold tiles with
# more polygons than a 32-bit reference has bits for (Purgas Station: 2^14 tiles leave 256).
target_compile_definitions(recastnavigation PUBLIC DT_POLYREF64=1)
set_target_properties(recastnavigation PROPERTIES POSITION_INDEPENDENT_CODE ON)
