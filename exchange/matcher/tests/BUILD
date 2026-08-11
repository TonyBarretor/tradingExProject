load("@rules_cc//cc:defs.bzl", "cc_test")

cc_test(
    name = "order_book_test",
    srcs = ["order_book_test.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    deps = [
        "//exchange/matcher:order_book",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "array_order_book_test",
    srcs = ["array_order_book_test.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    deps = [
        "//exchange/matcher:array_order_book",
        "//exchange/matcher:order_book",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)

cc_test(
    name = "matching_engine_test",
    srcs = ["matching_engine_test.cpp"],
    copts = [
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ],
    deps = [
        "//exchange/matcher:matching_engine",
        "@googletest//:gtest",
        "@googletest//:gtest_main",
    ],
)
