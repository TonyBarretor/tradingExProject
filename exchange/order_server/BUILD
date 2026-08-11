load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "order_messages",
    hdrs = ["order_messages.h"],
    visibility = ["//visibility:public"],
    deps = [
        "//common:types",
        "//exchange/matcher:book_events",
        "//exchange/matcher:order",
    ],
)
