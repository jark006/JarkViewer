set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

# H-02：为所有由 vcpkg 构建的 C/C++ 静态库生成 CFG 编译元数据。
# CET 影子堆栈属于最终 PE 的链接属性，由两个应用工程负责添加 /CETCOMPAT。
set(VCPKG_C_FLAGS_RELEASE "/guard:cf")
set(VCPKG_CXX_FLAGS_RELEASE "/guard:cf")
set(VCPKG_LINKER_FLAGS_RELEASE "/guard:cf")
