#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: build.sh [options]

Options:
  --configuration <id>   Generated configuration. Default: linux-x64-server
  --surface <name>       Generated surface directory. Default: bedrock
  --shim-source <file>   Generated binding_table.cpp to compile.
  --output <file>        Output shared library.
                         Default: artifacts/native/libHosihikari.Binding.Bedrock.Shim.so
  --levilamina-root <dir> Carrier header supplement root; also compiles the command director.
  --cxx <compiler>       C++ compiler. Default: g++, or the CXX environment variable.

The command director includes carrier headers and leaves its game calls unresolved: an ELF
shared object binds them lazily from the process at run time. Without a header root only the
generated table is built.
EOF
}

script_root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_root/../.." && pwd)"
configuration="linux-x64-server"
surface="bedrock"
shim_source=""
output="$repo_root/artifacts/native/libHosihikari.Binding.Bedrock.Shim.so"
levilamina_root=""
cxx="${CXX:-g++}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --configuration)
            configuration="${2:-}"
            shift 2
            ;;
        --surface)
            surface="${2:-}"
            shift 2
            ;;
        --shim-source)
            shim_source="${2:-}"
            shift 2
            ;;
        --output)
            output="${2:-}"
            shift 2
            ;;
        --levilamina-root)
            levilamina_root="${2:-}"
            shift 2
            ;;
        --cxx)
            cxx="${2:-}"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

shim_dir="$script_root/generated/$configuration/$surface"
if [ -z "$shim_source" ]; then
    shim_source="$shim_dir/binding_table.cpp"
fi
source_file="$(cd "$(dirname "$shim_source")" && pwd)/$(basename "$shim_source")"
if [ ! -f "$source_file" ]; then
    echo "Generated BindingShim sources are missing: $source_file" >&2
    exit 1
fi
if [ ! -f "$shim_dir/hosihikari_abi.h" ]; then
    echo "hosihikari_abi.h is missing under $shim_dir" >&2
    exit 1
fi

sources=("$source_file")
includes=(-I "$shim_dir")
defines=()
if [ -n "$levilamina_root" ]; then
    root="$(cd "$levilamina_root" && pwd)"
    if [ ! -d "$root/src" ]; then
        echo "$root carries no carrier headers; omit --levilamina-root to build the table alone." >&2
        exit 1
    fi
    for candidate in "$root/src/common/common" "$root/src"; do
        if [ -d "$candidate" ]; then
            includes+=(-I "$candidate" -I "$candidate/mc")
        fi
    done
    # The carrier's xmake.lua pins the header packages the director needs; xmake drops
    # every installed package under ~/.xmake/packages.
    if [ -d "$HOME/.xmake/packages" ]; then
        while IFS= read -r include_dir; do
            includes+=(-I "$include_dir")
        done < <(find "$HOME/.xmake/packages" -type d -name include)
    fi
    # There is no fmt library to import on this platform; compile it into the object.
    defines+=(-DFMT_HEADER_ONLY)
    sources+=("$script_root/command_director.cpp")
    sources+=("$script_root/event_bridge.cpp")
    sources+=("$script_root/container_bridge.cpp")
fi
sources+=("$script_root/inline_hook.cpp")
sources+=("$script_root/hook_bridge.cpp")

mkdir -p "$(dirname "$output")"
"$cxx" \
    -std=c++20 \
    -shared \
    -fPIC \
    -O2 \
    "${includes[@]}" \
    "${defines[@]}" \
    "${sources[@]}" \
    -o "$output" \
    -ldl

if command -v nm >/dev/null 2>&1; then
    exports="$(nm -D --defined-only "$output")"
    for symbol in hosihikari_get_binding_table_v1; do
        if ! printf '%s\n' "$exports" | grep -q "$symbol"; then
            echo "The built shim does not export $symbol." >&2
            exit 1
        fi
    done
    if [ -n "$levilamina_root" ] && ! printf '%s\n' "$exports" | grep -q 'hosihikari_bedrock_command_register'; then
        echo "The built shim does not export hosihikari_bedrock_command_register." >&2
        exit 1
    fi
    if [ -n "$levilamina_root" ] && ! printf '%s\n' "$exports" | grep -q 'hosihikari_bedrock_event_attach'; then
        echo "The built shim does not export hosihikari_bedrock_event_attach." >&2
        exit 1
    fi
fi

echo "Built $output"
