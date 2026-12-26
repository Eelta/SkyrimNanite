set(SNAN_DETOURS_DIR "$ENV{TRP_DEPENDENCY_ROOT}/detours" CACHE PATH
    "Nukem9/Detours source checkout")

if(NOT EXISTS "${SNAN_DETOURS_DIR}/detours/HideStaticLibSymbols.c")
    message(FATAL_ERROR "Detours source missing at '${SNAN_DETOURS_DIR}'. Set SNAN_DETOURS_DIR or TRP_DEPENDENCY_ROOT.")
endif()

add_library(SNANDetours STATIC
    "${SNAN_DETOURS_DIR}/detours/Detours.cpp"
    "${SNAN_DETOURS_DIR}/detours/Detours64.cpp"
    "${SNAN_DETOURS_DIR}/detours/HideStaticLibSymbols.c"
)
target_compile_features(SNANDetours PRIVATE cxx_std_17)
target_include_directories(SNANDetours
    PUBLIC "${SNAN_DETOURS_DIR}"
    PRIVATE
        "${SNAN_DETOURS_DIR}/detours/zydis/msvc"
        "${SNAN_DETOURS_DIR}/detours/zydis/src"
        "${SNAN_DETOURS_DIR}/detours/zydis/include"
        "${SNAN_DETOURS_DIR}/detours/zydis/dependencies/zycore/include"
)
target_compile_definitions(SNANDetours PRIVATE ZYDIS_STATIC_DEFINE WIN32 _LIB)
set_target_properties(SNANDetours PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
if(MSVC)
    target_compile_options(SNANDetours PRIVATE /W3 /Z7 /FS)
endif()

