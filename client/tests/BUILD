load("@rules_cc//cc:defs.bzl", "cc_test")

cc_test(
    name = "market_data_book_test",
    srcs = ["market_data_book_test.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    deps = [
        "//client:market_data_book",
        "//exchange/matcher:matching_engine",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)
