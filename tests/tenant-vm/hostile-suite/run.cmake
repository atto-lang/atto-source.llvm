# Passes a lowered guest and the digest from its manifest to a runner.
file(READ "${GUEST}/manifest.json" manifest)
string(JSON library GET "${manifest}" library)
string(JSON digest GET "${manifest}" sha256)
execute_process(COMMAND "${RUNNER}" "${GUEST}/${library}" "${digest}" "${CASES}" RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "hostile suite: ${result}")
endif()
