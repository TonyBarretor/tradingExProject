load("@rules_cc//cc:defs.bzl", "cc_binary")

cc_binary(
    name = "order_book_benchmark",
    srcs = ["order_book_benchmark.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    deps = [
        "//common:perf_utils",
        "//common:types",
        "//exchange/matcher:array_order_book",
        "//exchange/matcher:order_book",
    ],
)

cc_binary(
    name = "queue_benchmark",
    srcs = ["queue_benchmark.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    linkopts = ["-pthread"],
    deps = [
        "//common:lf_queue",
    ],
)
