load("@rules_cc//cc:defs.bzl", "cc_binary")

cc_binary(
    name = "exchange_main",
    srcs = ["exchange_main.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    linkopts = ["-pthread"],
    deps = [
        "//client:market_data_book",
        "//common:lf_queue",
        "//common:perf_utils",
        "//common:types",
        "//exchange/market_data:market_data_publisher",
        "//exchange/matcher:matching_engine",
    ],
)
