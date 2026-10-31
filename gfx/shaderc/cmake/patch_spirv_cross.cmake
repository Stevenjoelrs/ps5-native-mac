# Applied to the fetched SPIRV-Cross (FetchContent PATCH_COMMAND, run in its source dir; idempotent).
# SPIRV-Cross refuses PerVertexKHR fragment inputs for MSL. anyps5-shaderc lets it emit them as three
# stage-in fields and then collapses them onto the interpolated value (ShaderPipeline.cpp
# CollapsePerVertexInputs), which is exact for the AMD v_interp p0 + i*(p1-p0) + j*(p2-p0) pattern the
# recompiler emits. This was a hand edit in the Mac build tree before; now it is part of the build.
set(file "${CMAKE_CURRENT_SOURCE_DIR}/spirv_msl.cpp")
if(DEFINED SPIRV_MSL_FILE)
    set(file "${SPIRV_MSL_FILE}")
endif()
file(READ "${file}" text)
set(old "	if (storage == StorageClassInput && has_decoration(var.self, DecorationPerVertexKHR))\n		SPIRV_CROSS_THROW(\"PerVertexKHR decoration is not supported in MSL.\");\n")
string(FIND "${text}" "${old}" at)
if(at GREATER -1)
    string(REPLACE "${old}" "	// anyps5_shaderc normalizes PerVertexKHR stage-in fields after emission.\n" text "${text}")
    file(WRITE "${file}" "${text}")
    message(STATUS "SPIRV-Cross: PerVertexKHR MSL refusal removed")
endif()
