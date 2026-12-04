find_package(Git REQUIRED)
set(omni_upstream_revision 7bee43349f06c1ba979b1e36fb2a3e914ae24ab0)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${OMNI_LLAMA_CPP_OMNI_SOURCE}" rev-parse HEAD
    RESULT_VARIABLE git_result OUTPUT_VARIABLE upstream_head OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT git_result EQUAL 0 OR NOT upstream_head STREQUAL omni_upstream_revision)
    message(FATAL_ERROR "OMNI_LLAMA_CPP_OMNI_SOURCE must point to llama.cpp-omni at ${omni_upstream_revision} (found '${upstream_head}')")
endif()

set(LLAMA_BUILD_COMMON ON)
set(LLAMA_BUILD_TOOLS ON)
set(LLAMA_BUILD_SERVER OFF)
set(LLAMA_BUILD_APP OFF)
set(LLAMA_BUILD_UI OFF)
set(LLAMA_BUILD_TESTS OFF)
set(LLAMA_BUILD_EXAMPLES OFF)
set(LLAMA_OPENSSL OFF)
add_subdirectory("${OMNI_LLAMA_CPP_OMNI_SOURCE}" "${CMAKE_CURRENT_BINARY_DIR}/llama-cpp-omni" EXCLUDE_FROM_ALL)

# Build a source overlay exporting only the pinned synchronous kernel seams.
# The duplex engine itself is a separate target; the upstream checkout is untouched.
set(bridge_dir "${PROJECT_SOURCE_DIR}/integrations/llama-cpp-omni")
include("${CMAKE_CURRENT_LIST_DIR}/staged-omni-source.cmake")
get_target_property(upstream_sources omni SOURCES)
list(FIND upstream_sources omni.cpp original_tu)
if(original_tu EQUAL -1)
    message(FATAL_ERROR "Pinned llama.cpp-omni target no longer contains omni.cpp")
endif()
list(REMOVE_AT upstream_sources ${original_tu})

set(t2w_relative "token2wav/token2wav-impl.cpp")
set(t2w_source "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/${t2w_relative}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${t2w_source}")
file(READ "${t2w_source}" t2w)
set(voc_compute "omni::flow::profile::ScopeTimer _t(\"voc.compute\");\n        const ggml_status st = ggml_backend_graph_compute(model->backend, gf);")
omni_replace_required(t2w "${voc_compute}" [=[omni::flow::profile::ScopeTimer _t("voc.compute");
        auto* active = omni::staged::cpu_vocoder_active;
        if (active && !ggml_backend_is_cpu(model->backend)) active = nullptr;
        if (active) active->store(true, std::memory_order_relaxed);
        const ggml_status st = ggml_backend_graph_compute(model->backend, gf);
        if (active) active->store(false, std::memory_order_relaxed);]=])
set(staged_t2w "${CMAKE_CURRENT_BINARY_DIR}/token2wav_private_overlay.cpp")
file(GENERATE OUTPUT "${staged_t2w}" CONTENT "#include \"${bridge_dir}/vocoder_start.hpp\"\n${t2w}")
# The generated sources no longer live alongside upstream's private headers.
target_include_directories(omni PRIVATE "${bridge_dir}" "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/token2wav")
list(REMOVE_ITEM upstream_sources "${t2w_relative}")
set_property(TARGET omni PROPERTY SOURCES ${upstream_sources} "${staged_omni_source}" "${staged_t2w}")

add_library(omni_duplex "${bridge_dir}/engine.cpp" "${bridge_dir}/duplex-api.cpp")
target_link_libraries(omni_duplex PRIVATE omni omni::runtime)
target_include_directories(omni_duplex PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")
target_compile_features(omni_duplex PRIVATE cxx_std_20)

add_executable(omni_audio_run "${bridge_dir}/run.cpp" "${bridge_dir}/audio_device.cpp")
target_include_directories(omni_audio_run PRIVATE "${OMNI_LLAMA_CPP_OMNI_SOURCE}/vendor")
target_link_libraries(omni_audio_run PRIVATE omni::runtime omni_duplex)
if(APPLE)
    enable_language(OBJCXX)
    find_library(OMNI_FOUNDATION Foundation REQUIRED)
    add_executable(omni-duplex-helper "${PROJECT_SOURCE_DIR}/macos/Helper/main.cpp"
        "${PROJECT_SOURCE_DIR}/macos/Helper/model-directory.mm")
    target_include_directories(omni-duplex-helper PRIVATE "${OMNI_LLAMA_CPP_OMNI_SOURCE}/vendor")
    target_compile_features(omni-duplex-helper PRIVATE cxx_std_20)
    set_target_properties(omni-duplex-helper PROPERTIES OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(omni-duplex-helper PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(omni-duplex-helper PRIVATE omni_duplex "${OMNI_FOUNDATION}")
endif()
if(BUILD_TESTING)
    # Same worker and protocol, no loaded models or physical audio device.
    add_executable(omni_session_fixture EXCLUDE_FROM_ALL "${bridge_dir}/run.cpp" "${PROJECT_SOURCE_DIR}/tests/session_engine.cpp")
    target_compile_definitions(omni_session_fixture PRIVATE OMNI_SESSION_FIXTURE)
    target_include_directories(omni_session_fixture PRIVATE "${bridge_dir}" "${OMNI_LLAMA_CPP_OMNI_SOURCE}/vendor")
    target_link_libraries(omni_session_fixture PRIVATE omni::runtime)

    add_executable(omni_bundle_probe EXCLUDE_FROM_ALL "${PROJECT_SOURCE_DIR}/tests/model_bundle.cpp")
    target_include_directories(omni_bundle_probe PRIVATE "${bridge_dir}")
    target_link_libraries(omni_bundle_probe PRIVATE omni_duplex)
    target_compile_features(omni_bundle_probe PRIVATE cxx_std_20)

    enable_language(C)
    add_executable(omni_c_api_probe EXCLUDE_FROM_ALL "${PROJECT_SOURCE_DIR}/tests/duplex_c_api.c")
    target_compile_features(omni_c_api_probe PRIVATE c_std_11)
    target_link_libraries(omni_c_api_probe PRIVATE omni_duplex)
endif()
if(APPLE)
    find_library(OMNI_AUDIO_TOOLBOX AudioToolbox REQUIRED)
    target_link_libraries(omni_audio_run PRIVATE "${OMNI_AUDIO_TOOLBOX}")
    set(plist "${bridge_dir}/audio-info.plist")
    target_link_options(omni_audio_run PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${plist}")
    set_property(TARGET omni_audio_run APPEND PROPERTY LINK_DEPENDS "${plist}")
endif()
