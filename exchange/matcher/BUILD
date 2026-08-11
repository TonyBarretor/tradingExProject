load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "order",
    hdrs = ["order.h"],
    visibility = ["//visibility:public"],
    deps = ["//common:types"],
)

cc_library(
    name = "price_level",
    hdrs = ["price_level.h"],
    visibility = ["//visibility:public"],
    deps = [
        ":order",
        "//common:types",
    ],
)

cc_library(
    name = "book_events",
    hdrs = ["book_events.h"],
    visibility = ["//visibility:public"],
    deps = ["//common:types"],
)

cc_library(
    name = "order_book",
    srcs = ["order_book.cpp"],
    hdrs = ["order_book.h"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":book_events",
        ":order",
        ":price_level",
        "//common:mem_pool",
        "//common:types",
    ],
)

cc_library(
    name = "array_order_book",
    srcs = ["array_order_book.cpp"],
    hdrs = ["array_order_book.h"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":book_events",
        ":order",
        ":price_level",
        "//common:mem_pool",
        "//common:types",
    ],
)

cc_library(
    name = "matching_engine",
    srcs = ["matching_engine.cpp"],
    hdrs = ["matching_engine.h"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    visibility = ["//visibility:public"],
    deps = [
        ":order_book",
        "//common:lf_queue",
        "//common:types",
        "//exchange/market_data:market_data_publisher",
        "//exchange/market_data:market_update",
        "//exchange/order_server:order_messages",
    ],
)
