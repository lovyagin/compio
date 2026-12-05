#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$HERE"

usage() {
    printf '%s\n' \
        'Usage: ./clean.sh <target> [target ...]' \
        '' \
        'Targets:' \
        '  results  test archives, WAL and raw files, captured logs' \
        '  builds   build directories and binaries' \
        '  deps     downloaded zstd/zlib/zran sources and vcpkg packages' \
        '  data     downloaded corpus and generated random data' \
        '  reports  generated TeX, PDF, figures and report caches' \
        '  all      everything above'
}

clean_results() {
    rm -f ./*.compio ./*.wal ./*.raw ./article_compare_* ./bench_[0-9]*
    rm -f ./bin/*.compio ./bin/*.wal ./bin/*.raw ./bin/article_compare_*
    rm -f ./bin/bench_[0-9]*
    rm -f ./bin/out/*
    rm -rf ./results/*
}

clean_builds() {
    rm -rf ./build ./build-debug ./bench_tests ./bench_tests_debug
    rm -f ./bin/bench_tests ./bin/bench_tests_debug ./bin/test_*
}

clean_deps() {
    rm -rf ./.deps/zstd ./.deps/zlib ./.deps/zran ./.deps/archives ./.deps/vcpkg_installed
}

clean_data() {
    rm -rf ./bin/data
}

clean_reports() {
    rm -rf ./results/report ./report/__pycache__
}

if [ "$#" -eq 0 ]; then
    usage
    exit 1
fi

for target in "$@"; do
    case "$target" in
        results) clean_results ;;
        builds) clean_builds ;;
        deps) clean_deps ;;
        data) clean_data ;;
        reports) clean_reports ;;
        all)
            clean_results
            clean_builds
            clean_deps
            clean_data
            clean_reports
            ;;
        *)
            usage
            exit 1
            ;;
    esac
done
