# Only vendor.sh uses this target, to record the bridge's dependencies too.
set(sources "${CMAKE_CURRENT_SOURCE_DIR}/../../../Sources")
add_library(dklhost STATIC "${CMAKE_SOURCE_DIR}/FEXCore/Source/DarwinFeatures.cpp"
  "${sources}/FEXCore/host/host.cpp" "${sources}/FEXCore/host/bridge.cpp")
target_include_directories(dklhost PRIVATE "${CMAKE_SOURCE_DIR}/FEXCore/Source" "${sources}/FEXCore" "${sources}/CDockless/vm")
target_link_libraries(dklhost PRIVATE FEXCore FEXCore_Base JemallocDummy)
