# SPDX-License-Identifier: GPL-2.0
# COPYRIGHT(C) 2026 Samsung Electronics Co., Ltd. All Right Reserved.

function __unstripped_dirs() {
    local bazel_cache_dir=$1
    find ${bazel_cache_dir} -type d -name 'unstripped'
    find ${bazel_cache_dir} -type d -name '*_consolidate'
    find ${bazel_cache_dir} -type d -name '*_consolidate_*'
}

function __out_dir_dirs() {
    local bazel_cache_dir=$1
    find ${bazel_cache_dir} -type d -name 'out_dir'
}

function __vmlinux_files_4k() {
    local root_dir=$1
    local vmlinux=$(find ${root_dir}/out -name vmlinux | sed -e '/16k/d')
    echo ${vmlinux}
}

function __ko_files_4k() {
    local bazel_cache_dir=$1
    for d in $(__unstripped_dirs ${bazel_cache_dir} | sed -e '/16k/d'); do
        find ${d} -type f -name '*.ko'
    done
}

function __extra_files_4k() {
    local root_dir=$1
    local vmlinux=$(find ${root_dir}/out -name vmlinux | sed -e '/16k/d')
    local out_dir=$(dirname ${vmlinux})
    __extra_files ${out_dir}
}

function __config_files_4k() {
    local bazel_cache_dir=$1
    for d in $(__out_dir_dirs ${bazel_cache_dir} | sed -e '/16k/d'); do
        find ${d} -type f -name '.config'
    done
}

function __vmlinux_files_16k() {
    local root_dir=$1
    local vmlinux=$(find ${root_dir}/out -name vmlinux | grep '16k')
    echo ${vmlinux}
}

function __ko_files_16k() {
    local bazel_cache_dir=$1
    for d in $(__unstripped_dirs ${bazel_cache_dir} | grep '16k'); do
        find ${d} -type f -name '*.ko'
    done
}

function __extra_files_16k() {
    local root_dir=$1
    local vmlinux=$(find ${root_dir}/out -name vmlinux | grep '16k')
    local out_dir=$(dirname ${vmlinux})
    __extra_files ${out_dir}
}

function __config_files_16k() {
    local bazel_cache_dir=$1
    for d in $(__out_dir_dirs ${bazel_cache_dir} | grep '16k'); do
        find ${d} -type f -name '.config'
    done
}

function sec_ksymbol_collect() {
    local page_size=$1
    local root_dir=$2
    local bazel_cache_dir=$3
    local ksymbol_dir=${root_dir}/ksymbol_${page_size}
    mkdir -p ${ksymbol_dir}/modules
    mkdir -p ${ksymbol_dir}/extras
    for f in $(__vmlinux_files_${page_size} ${root_dir}); do cp ${f} ${ksymbol_dir}/; done
    for t in common soc-repo msm-kernel vendor; do
        mkdir -p ${ksymbol_dir}/modules/${t}
        for f in $(__ko_files_${page_size} ${bazel_cache_dir} | grep -E "\/bin\/${t}\/"); do cp ${f} ${ksymbol_dir}/modules/${t}; done
    done
    for f in $(__config_files_${page_size} ${bazel_cache_dir}); do
        d=$(dirname ${f})
        d=$(echo ${d} | sed -e 's#^.\+bazel-out/##')
        mkdir -p ${ksymbol_dir}/extras/${d}
        cp ${f} ${ksymbol_dir}/extras/${d}/
    done
}
