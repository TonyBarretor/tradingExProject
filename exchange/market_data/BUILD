load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "market_update",
    hdrs = ["market_update.h"],
    visibility = ["//visibility:public"],
    deps = ["//common:types"],
)

cc_library(
    name = "market_data_publisher",
    hdrs = ["market_data_publisher.h"],
    visibility = ["//visibility:public"],
    deps = [
        ":market_update",
        "//common:lf_queue",
        "//common:types",
    ],
)
