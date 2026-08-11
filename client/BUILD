load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "market_data_book",
    hdrs = ["market_data_book.h"],
    visibility = ["//visibility:public"],
    deps = [
        "//common:types",
        "//exchange/market_data:market_update",
        "//exchange/matcher:price_level",
    ],
)
