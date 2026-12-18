if (NOT CMAKE_EXPORT_COMPILE_COMMANDS OR NOT CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
    message(FATAL_ERROR
        "BBT_COROUTINE_ENABLE_SAFETY_CHECK requires CMAKE_EXPORT_COMPILE_COMMANDS=ON with Ninja or Makefiles")
endif()

find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
# STRING 保留原始输入，避免 FILEPATH 在检查相对路径前把它转换成绝对路径。
set(BBT_CHECK "$ENV{BBT_CHECK}" CACHE STRING "Absolute path to trusted bbt_check.py")
set(BBTCO_PLUGIN "$ENV{BBTCO_PLUGIN}" CACHE STRING "Absolute path to trusted bbtco plugin.json")

# clangd 必须能用检查驱动相同的规则从 PATH 找到；不从被检查的项目加载工具。
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -IB -c [=[
import os
from pathlib import Path
import shutil
import sys

root = Path(sys.argv[1]).resolve()
for name, value in zip(('BBT_CHECK', 'BBTCO_PLUGIN'), sys.argv[2:]):
    path = Path(value)
    if not (path.is_absolute() and path.is_file() and path == path.resolve() and not path.is_relative_to(root)):
        sys.exit(f'{name} must be an absolute path to an existing, non-symlink file outside PROJECT_SOURCE_DIR')

path_env = os.pathsep.join(path for path in os.get_exec_path() if Path(path).is_absolute())
clangd = shutil.which('clangd', path=path_env)
if not clangd or Path(clangd).resolve().is_relative_to(root):
    sys.exit('trusted clangd outside PROJECT_SOURCE_DIR is required on an absolute PATH entry')
]=] "${PROJECT_SOURCE_DIR}" "${BBT_CHECK}" "${BBTCO_PLUGIN}"
    RESULT_VARIABLE _bbt_safety_prerequisites
    ERROR_VARIABLE _bbt_safety_error)
if (NOT _bbt_safety_prerequisites STREQUAL "0")
    message(FATAL_ERROR "BBT_COROUTINE_ENABLE_SAFETY_CHECK: ${_bbt_safety_prerequisites}: ${_bbt_safety_error}")
endif()

set(_bbt_safety_examples async coroutine copool waitfor)
set(_bbt_safety_tus)
foreach (_bbt_example IN LISTS _bbt_safety_examples)
    list(APPEND _bbt_safety_tus --tu "examples/${_bbt_example}/main.cc")
endforeach()

add_custom_target(coroutine_safety_check
    COMMAND "${Python3_EXECUTABLE}" -IB "${BBT_CHECK}"
        --root "${PROJECT_SOURCE_DIR}"
        --cdb "${CMAKE_BINARY_DIR}/compile_commands.json"
        --plugin "${BBTCO_PLUGIN}"
        ${_bbt_safety_tus}
    VERBATIM)

if (NEED_EXAMPLE)
    foreach (_bbt_example IN LISTS _bbt_safety_examples)
        add_dependencies(${_bbt_example} coroutine_safety_check)
    endforeach()
endif()
