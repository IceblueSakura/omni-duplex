set(audition_relative "audition.cpp")
set(audition_source "${OMNI_LLAMA_CPP_OMNI_SOURCE}/tools/omni/${audition_relative}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${audition_source}")
file(READ "${audition_source}" audition_code)

set(staged_audition "${CMAKE_CURRENT_BINARY_DIR}/audition_private_overlay.cpp")
file(GENERATE OUTPUT "${staged_audition}" CONTENT "${audition_code}\n#include \"staged-audition.inc\"\n")
list(REMOVE_ITEM upstream_sources "${audition_relative}")
list(APPEND staged_omni_extra_sources "${staged_audition}")
