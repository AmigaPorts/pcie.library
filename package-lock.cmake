# CPM Package Lock
# This file should be committed to version control

# CPMLicenses.cmake
CPMDeclarePackage(CPMLicenses.cmake
  VERSION 0.0.4
  GITHUB_REPOSITORY TheLartians/CPMLicenses.cmake
)
# Common CMake additions for Amiga
CPMDeclarePackage(CMakeAmigaCommon
  VERSION 1.0.9
  GIT_TAG 3ffdf1dc50372505dcdb3e6dcdb216dfc791301c
  GITHUB_REPOSITORY AmigaPorts/cmake-amiga-common-library
)
# Emu68 devicetree.resource
CPMDeclarePackage(devicetree.resource
  GIT_TAG 84fe330ef7a975407008ab3652f08fd4e96e0786
  GITHUB_REPOSITORY AmigaPorts/devicetree.resource
  EXCLUDE_FROM_ALL YES
)
# Common 68k and native OS4 SDK
CPMDeclarePackage(interrupt.library
  GIT_TAG 879f7c1f546f84736414296cfb6bdd32cb991818
  GITHUB_REPOSITORY AmigaPorts/interrupt.library
  DOWNLOAD_ONLY YES
)
