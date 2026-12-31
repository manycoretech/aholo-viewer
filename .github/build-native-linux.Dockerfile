# Linux build environment pinned to Ubuntu 22.04 (glibc 2.35).
# The GitHub runner itself now runs Ubuntu 26.04, but building inside this
# image keeps splat-transform native binaries runnable on the documented
# Ubuntu 22.04 baseline instead of adopting the newer runner glibc.
#
# Toolchain versions are build args and can be overridden from outside:
#   docker build \
#     --build-arg CMAKE_VERSION=4.5.1 \
#     --build-arg NINJA_VERSION=1.13.2 \
#     --build-arg NODE_VERSION=24 \
#     -t aholo-native-linux:22.04 \
#     -f .github/build-native-linux.Dockerfile .github

FROM ubuntu:22.04

ARG TARGETARCH
ARG CMAKE_VERSION=4.5.1
ARG NINJA_VERSION=1.13.2
ARG NODE_VERSION=24

ENV DEBIAN_FRONTEND=noninteractive

# Clang 23 uses LLVM libc++, libc++abi, libunwind, and compiler-rt builtins;
# the executable links those runtimes statically. glibc and the user-installed
# Vulkan loader remain external.
RUN apt-get update && apt-get install -y --no-install-recommends \
        autoconf automake build-essential ca-certificates curl git gnupg libtool lsb-release \
        nasm perl pkg-config python3 python-is-python3 software-properties-common \
        unzip wget xz-utils zip \
    && rm -rf /var/lib/apt/lists/*

# clang-23, clang-scan-deps (clang-tools-23), and LLVM C++ runtimes from the
# official apt.llvm.org script. Configure clang++/c++ driver .cfg files before
# vcpkg bootstrap so both vcpkg ports and the CMake build compile C++ against
# LLVM libc++ (std::__1 ABI), while C invocations (cc/clang) remain unaffected.
RUN wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh \
    && chmod +x /tmp/llvm.sh \
    && /tmp/llvm.sh 23 \
    && apt-get install -y --no-install-recommends \
        clang-tools-23 libclang-rt-23-dev libc++-23-dev libc++abi-23-dev libunwind-23-dev \
    && rm -rf /tmp/llvm.sh /var/lib/apt/lists/* \
    && printf '%s\n' '-stdlib=libc++' > /usr/lib/llvm-23/bin/clang++.cfg \
    && ln -sf /usr/lib/llvm-23/bin/clang++.cfg /usr/lib/llvm-23/bin/c++.cfg \
    && ln -sf /usr/lib/llvm-23/bin/clang++.cfg /usr/lib/llvm-23/bin/g++.cfg \
    && ln -sf /usr/lib/llvm-23/bin/clang++.cfg /usr/bin/clang++.cfg \
    && ln -sf /usr/lib/llvm-23/bin/clang++.cfg /usr/bin/clang++-23.cfg \
    && ln -sf /usr/lib/llvm-23/bin/clang++.cfg /usr/bin/c++.cfg \
    && update-alternatives --install /usr/bin/clang clang /usr/bin/clang-23 20 \
    && update-alternatives --install /usr/bin/clang++ clang++ /usr/bin/clang++-23 20 \
    && update-alternatives --install /usr/bin/cc cc /usr/bin/clang-23 20 \
    && update-alternatives --install /usr/bin/c++ c++ /usr/bin/clang++-23 20 \
    && update-alternatives --install /usr/bin/clang-scan-deps clang-scan-deps /usr/lib/llvm-23/bin/clang-scan-deps 20 \
    && update-alternatives --set clang /usr/bin/clang-23 \
    && update-alternatives --set clang++ /usr/bin/clang++-23 \
    && update-alternatives --set cc /usr/bin/clang-23 \
    && update-alternatives --set c++ /usr/bin/clang++-23 \
    && update-alternatives --set clang-scan-deps /usr/lib/llvm-23/bin/clang-scan-deps \
    && printf '%s\n' \
        'import json, pathlib, subprocess' \
        'cxx = "/usr/bin/c++"' \
        'llvm_root = pathlib.Path("/usr/lib/llvm-23")' \
        'std_dir = llvm_root / "share/libc++/v1"' \
        'inc_dir = llvm_root / "include/c++/v1"' \
        'assert (std_dir / "std.cppm").is_file(), f"Missing {std_dir}/std.cppm"' \
        'assert (inc_dir / "__config").is_file(), f"Missing {inc_dir}/__config"' \
        'inc_dir_str = str(inc_dir.resolve())' \
        'cxx_v = subprocess.check_output([cxx, "-E", "-x", "c++", "-v", "/dev/null"], stderr=subprocess.STDOUT, text=True)' \
        'inc_lines = [str(pathlib.Path(line.strip()).resolve()) for line in cxx_v.splitlines() if line.startswith(" /") and " " not in line.strip()]' \
        'assert inc_dir_str in cxx_v or inc_dir_str in inc_lines, f"c++ did not load libc++ ({inc_dir_str}):\n{cxx_v}"' \
        'printed = pathlib.Path(subprocess.check_output([cxx, "-print-file-name=libc++.modules.json"], text=True).strip())' \
        'candidates = [printed, *sorted(llvm_root.rglob("libc++.modules.json"))]' \
        'mod_json = next((p.resolve() for p in candidates if p.is_file()), None)' \
        'assert mod_json is not None, f"libc++.modules.json not found: {candidates}"' \
        'sys_inc_dirs = list(dict.fromkeys([' \
        '    *(str(p.parent.resolve()) for p in sorted(llvm_root.glob("include/**/c++/v1/__config_site")) if p.parent.resolve() != inc_dir.resolve()),' \
        '    inc_dir_str,' \
        ']))' \
        'data = json.loads(mod_json.read_text())' \
        'for mod in data.get("modules", []):' \
        '    src = pathlib.Path(mod["source-path"])' \
        '    resolved = src if src.is_absolute() else (mod_json.parent / src).resolve()' \
        '    if not resolved.is_file():' \
        '        resolved = (std_dir / src.name).resolve()' \
        '    assert resolved.is_file(), f"Missing module source: {resolved}"' \
        '    mod["source-path"] = str(resolved)' \
        '    local_args = mod.get("local-arguments")' \
        '    if (isinstance(local_args, dict) and "system-include-directories" in local_args) or mod.get("is-std-library"):' \
        '        if not isinstance(local_args, dict):' \
        '            local_args = {}' \
        '            mod["local-arguments"] = local_args' \
        '        local_args["system-include-directories"] = sys_inc_dirs' \
        'mod_json.write_text(json.dumps(data, indent=2) + "\n")' \
        'if not printed.is_file():' \
        '    triple = subprocess.check_output([cxx, "-dumpmachine"], text=True).strip()' \
        '    target = llvm_root / "lib" / triple / "libc++.modules.json"' \
        '    target.parent.mkdir(parents=True, exist_ok=True)' \
        '    target.unlink(missing_ok=True)' \
        '    target.symlink_to(mod_json)' \
        '    printed = pathlib.Path(subprocess.check_output([cxx, "-print-file-name=libc++.modules.json"], text=True).strip())' \
        'if not printed.is_file():' \
        '    search = subprocess.check_output([cxx, "-print-search-dirs"], text=True)' \
        '    lib_line = next(line.split("=", 1)[1].strip() for line in search.splitlines() if line.startswith("libraries:"))' \
        '    lib_dir = next(pathlib.Path(d) for d in lib_line.split(":") if d and pathlib.Path(d).is_dir())' \
        '    target = lib_dir / "libc++.modules.json"' \
        '    target.unlink(missing_ok=True)' \
        '    target.symlink_to(mod_json)' \
        '    printed = pathlib.Path(subprocess.check_output([cxx, "-print-file-name=libc++.modules.json"], text=True).strip())' \
        'assert printed.is_file(), f"-print-file-name still unresolved: {printed}"' \
        | python3 -

# CMake from the official Kitware release binaries.
# Docker's TARGETARCH is amd64/arm64; Kitware's assets use x86_64/aarch64.
RUN case "${TARGETARCH}" in \
        amd64) cmake_arch=x86_64 ;; \
        arm64) cmake_arch=aarch64 ;; \
        *) echo "unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
    esac \
    && curl -fsSL "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-${cmake_arch}.tar.gz" \
        | tar -xz --strip-components=1 -C /usr/local

# Ninja from the official release binaries. The presets pin /usr/bin/ninja,
# and CMake 4.x wants Ninja >= 1.11, so install 1.13+ there directly.
RUN case "${TARGETARCH}" in \
        amd64) ninja_archive=ninja-linux.zip ;; \
        arm64) ninja_archive=ninja-linux-aarch64.zip ;; \
        *) echo "unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
    esac \
    && curl -fsSL "https://github.com/ninja-build/ninja/releases/download/v${NINJA_VERSION}/${ninja_archive}" \
        -o /tmp/ninja.zip \
    && unzip -o /tmp/ninja.zip -d /usr/bin \
    && chmod +x /usr/bin/ninja \
    && rm /tmp/ninja.zip

# Verify CMake 4.5 + Ninja + C++23 `import std;` with static LLVM libc++/compiler-rt/libunwind.
RUN mkdir -p /tmp/check_std \
    && printf '%s\n' \
        'cmake_minimum_required(VERSION 4.5)' \
        'project(check_std LANGUAGES CXX)' \
        'set(CMAKE_CXX_EXTENSIONS OFF)' \
        'add_executable(check_std main.cpp)' \
        'target_compile_features(check_std PRIVATE cxx_std_23)' \
        'target_link_options(check_std PRIVATE -stdlib=libc++ --rtlib=compiler-rt --unwindlib=libunwind -Wl,--exclude-libs,ALL -static-libstdc++ -static-libgcc)' \
        > /tmp/check_std/CMakeLists.txt \
    && printf '%s\n' \
        'import std;' \
        'int main() {' \
        '    std::vector<std::string> v = {"clang", "23", "libc++"};' \
        '    std::ostringstream oss;' \
        '    for (const auto& s : v) { oss << s; }' \
        '    try { throw std::runtime_error(oss.str()); }' \
        '    catch (const std::exception& e) { return std::string(e.what()) == "clang23libc++" ? 0 : 1; }' \
        '}' > /tmp/check_std/main.cpp \
    && cmake -S /tmp/check_std -B /tmp/check_std/build -G Ninja \
        -DCMAKE_CXX_COMPILER=/usr/bin/c++ \
        -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja \
    && cmake --build /tmp/check_std/build \
    && /tmp/check_std/build/check_std \
    && ! readelf -d /tmp/check_std/build/check_std | grep -E 'NEEDED.*(libc\+\+|libc\+\+abi|libstdc\+\+|libunwind|libgcc_s|libclang_rt)' \
    && ! readelf --version-info /tmp/check_std/build/check_std | grep -E 'GLIBCXX_|CXXABI_' \
    && [ "$(readelf -Ws /tmp/check_std/build/check_std | grep -c '__1')" -gt 0 ] \
    && rm -rf /tmp/check_std

# Native E2E regression tests also use this image and need Node.js plus a
# runtime Vulkan loader and software ICD (lavapipe). Keep libvulkan-dev absent
# so the binary stays free of a dynamic libvulkan NEEDED entry.
RUN apt-get update && apt-get install -y --no-install-recommends \
        libvulkan1 mesa-vulkan-drivers \
    && rm -rf /var/lib/apt/lists/*
RUN curl -fsSL https://fnm.vercel.app/install | bash -s -- --skip-shell
ENV FNM_DIR=/root/.local/share/fnm \
    PATH="/root/.local/share/fnm:${PATH}"
RUN fnm install "${NODE_VERSION}"
ENV PATH="/root/.local/share/fnm/aliases/default/bin:${PATH}"

# vcpkg tool + toolchain bootstrapped on the pinned 22.04 base, so vcpkg-built
# dependencies also keep the Ubuntu 22.04 glibc requirement. Clone the default
# branch with full history so manifest baselines and older port trees resolve.
# CI changes VCPKG_CACHE_KEY with the registry configuration to refresh this layer.
ARG VCPKG_CACHE_KEY
RUN git clone https://github.com/microsoft/vcpkg /opt/vcpkg \
    && /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics

ENV VCPKG_ROOT=/opt/vcpkg
ENV PATH="/opt/vcpkg:${PATH}"
