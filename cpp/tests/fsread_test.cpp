// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#include <string>

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif

namespace {

struct Reply {
    int exit = -1;
    std::string out;
    std::string err;
};

Reply helper(const std::string &request) {
    int input[2] = {-1, -1};
    int output[2] = {-1, -1};
    int errors[2] = {-1, -1};
    if (::pipe(input) != 0 || ::pipe(output) != 0 || ::pipe(errors) != 0) return {};
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(input[0], STDIN_FILENO);
        ::dup2(output[1], STDOUT_FILENO);
        ::dup2(errors[1], STDERR_FILENO);
        ::close(input[0]); ::close(input[1]); ::close(output[0]); ::close(output[1]); ::close(errors[0]); ::close(errors[1]);
        char *const argv[] = {const_cast<char *>(WS_CONTROL), const_cast<char *>("fs-read"), nullptr};
        ::execv(argv[0], argv);
        ::_exit(127);
    }
    ::close(input[0]); ::close(output[1]); ::close(errors[1]);
    (void)::write(input[1], request.data(), request.size());
    ::close(input[1]);
    auto slurp = [](int fd) { std::string text; char buf[1024]; for (;;) { const ssize_t n = ::read(fd, buf, sizeof buf); if (n <= 0) return text; text.append(buf, static_cast<std::size_t>(n)); } };
    Reply reply;
    reply.out = slurp(output[0]);
    reply.err = slurp(errors[0]);
    ::close(output[0]); ::close(errors[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    reply.exit = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return reply;
}

TEST(FsRead, ConfigReplyMatchesGoRecordedBytes) {
    ws::test::TempDir dir;
    const std::string path = dir("config.json");
    std::ofstream(path, std::ios::binary) << "{\"root\":\"x\"}\n";
    const Reply reply = helper("{\"group\":\"config\",\"config_path\":\"" + path + "\"}\n");
    ASSERT_EQ(reply.exit, 0) << reply.err;
    EXPECT_EQ(reply.err, "");
    EXPECT_EQ(reply.out, "{\"value\":\"{\\\"root\\\":\\\"x\\\"}\\n\"}\n");
}

TEST(FsRead, ConfigErrorMatchesGoRecordedBytes) {
    ws::test::TempDir dir;
    const std::string path = dir("missing.json");
    const Reply reply = helper("{\"group\":\"config\",\"config_path\":\"" + path + "\"}\n");
    ASSERT_EQ(reply.exit, 0) << reply.err;
    EXPECT_EQ(reply.err, "");
    EXPECT_EQ(reply.out, "{\"value\":\"\",\"error\":\"config loader: read " + path + ": open " + path + ": no such file or directory\"}\n");
}

TEST(FsRead, FormatReplyMatchesGoRecordedBytes) {
    const Reply reply = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{}}\n");
    ASSERT_EQ(reply.exit, 0) << reply.err;
    EXPECT_EQ(reply.err, "");
    EXPECT_EQ(reply.out, "{\"value\":1}\n");
}

TEST(FsRead, RequestDecoderAcceptsTrailingBytes) {
    const Reply reply = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{}} trailing");
    ASSERT_EQ(reply.exit, 0) << reply.err;
    EXPECT_EQ(reply.out, "{\"value\":1}\n");
}

TEST(FsRead, ConfigUsesTheRealGoConfigDecoder) {
    const Reply unknown = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{\"unknown\":5}}\n");
    ASSERT_EQ(unknown.exit, 0) << unknown.err;
    EXPECT_EQ(unknown.out, "{\"value\":1}\n");

    const Reply number = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":5}\n");
    EXPECT_EQ(number.exit, 2);
    EXPECT_EQ(number.out, "");
    EXPECT_EQ(number.err, "fs-read: parse the config on stdin: json: cannot unmarshal number into Go value of type engine.Config\n");

    const Reply large = helper("{\"group\":\"format\",\"config\":{\"log_keep\":9223372036854775808}}\n");
    EXPECT_EQ(large.exit, 2);
    EXPECT_EQ(large.out, "");
    EXPECT_EQ(large.err, "fs-read: parse the config on stdin: json: cannot unmarshal number 9223372036854775808 into Go struct field Config.log_keep of type int\n");
}

TEST(FsRead, HelperRequestFailureCorpus) {
    const Reply empty = helper("");
    EXPECT_EQ(empty.exit, 2);
    EXPECT_EQ(empty.err, "fs-read: read the request on stdin: EOF\n");
    const Reply whitespace = helper(" \t\n");
    EXPECT_EQ(whitespace.exit, 2);
    EXPECT_EQ(whitespace.err, "fs-read: read the request on stdin: EOF\n");
    const Reply garbage = helper("xx");
    EXPECT_EQ(garbage.exit, 2);
    EXPECT_EQ(garbage.err, "fs-read: read the request on stdin: invalid character 'x' looking for beginning of value\n");
    const Reply truncated = helper("{\"group\"");
    EXPECT_EQ(truncated.exit, 2);
    EXPECT_EQ(truncated.err, "fs-read: read the request on stdin: unexpected EOF\n");
    const Reply array = helper("[1]");
    EXPECT_EQ(array.exit, 2);
    EXPECT_EQ(array.err, "fs-read: read the request on stdin: json: cannot unmarshal array into Go value of type engine.fsReadRequest\n");
    const Reply string = helper("\"s\"");
    EXPECT_EQ(string.exit, 2);
    EXPECT_EQ(string.err, "fs-read: read the request on stdin: json: cannot unmarshal string into Go value of type engine.fsReadRequest\n");
    const Reply null = helper("null");
    EXPECT_EQ(null.exit, 2);
    EXPECT_EQ(null.err, "fs-read: unknown group \"\"\n");
    const Reply group_number = helper("{\"group\":5}");
    EXPECT_EQ(group_number.exit, 2);
    EXPECT_EQ(group_number.err, "fs-read: read the request on stdin: json: cannot unmarshal number into Go struct field fsReadRequest.group of type string\n");
    const std::vector<std::pair<std::string, std::string>> extra = {
        {"y", "invalid character 'y' looking for beginning of value"},
        {"}", "invalid character '}' looking for beginning of value"},
        {"{\"a\" x}", "invalid character 'x' after object key"},
        {"{\"group\":}", "invalid character '}' looking for beginning of value"},
        {"5", "json: cannot unmarshal number into Go value of type engine.fsReadRequest"},
        {"true", "json: cannot unmarshal bool into Go value of type engine.fsReadRequest"},
        {"{\"group\":true}", "json: cannot unmarshal bool into Go struct field fsReadRequest.group of type string"},
        {"{\"group\":[1]}", "json: cannot unmarshal array into Go struct field fsReadRequest.group of type string"},
        {"{\"group\":\"config\",\"config_path\":5}", "json: cannot unmarshal number into Go struct field fsReadRequest.config_path of type string"},
        {"{\"group\":\"config\",\"config_path\":[]}", "json: cannot unmarshal array into Go struct field fsReadRequest.config_path of type string"},
    };
    for (const auto &[request, error] : extra) {
        const Reply reply = helper(request);
        EXPECT_EQ(reply.exit, 2) << request;
        EXPECT_EQ(reply.err, "fs-read: read the request on stdin: " + error + "\n") << request;
    }
    const Reply duplicate = helper("{\"group\":\"zzz\",\"group\":\"config\",\"config_path\":\"/nonexist\"}");
    EXPECT_EQ(duplicate.exit, 0);
    EXPECT_EQ(duplicate.out, "{\"value\":\"\",\"error\":\"config loader: read /nonexist: open /nonexist: no such file or directory\"}\n");
    const Reply case_insensitive = helper("{\"GROUP\":\"config\",\"CONFIG_PATH\":\"/nonexist\"}");
    EXPECT_EQ(case_insensitive.exit, 0);
    EXPECT_EQ(case_insensitive.out, "{\"value\":\"\",\"error\":\"config loader: read /nonexist: open /nonexist: no such file or directory\"}\n");
    const Reply first_duplicate_type_error = helper("{\"group\":5,\"GROUP\":\"config\"}");
    EXPECT_EQ(first_duplicate_type_error.exit, 2);
    EXPECT_EQ(first_duplicate_type_error.err,
              "fs-read: read the request on stdin: json: cannot unmarshal number into Go struct field fsReadRequest.group of type string\n");
    const Reply unknown_group_ignores_bad_config = helper("{\"group\":\"zzz\",\"config\":5}");
    EXPECT_EQ(unknown_group_ignores_bad_config.exit, 2);
    EXPECT_EQ(unknown_group_ignores_bad_config.err, "fs-read: unknown group \"zzz\"\n");
    const Reply invalid_utf8 = helper("{\"group\":\"\xFF\xFE\"}");
    EXPECT_EQ(invalid_utf8.exit, 2);
    EXPECT_EQ(invalid_utf8.err, "fs-read: unknown group \"\xEF\xBF\xBD\xEF\xBF\xBD\"\n");
    const Reply nonprintable = helper("{\"group\":\"\\u0080\\u200b\\u2028\\ufffe\\udbff\\udfff\"}");
    EXPECT_EQ(nonprintable.exit, 2);
    EXPECT_EQ(nonprintable.err, "fs-read: unknown group \"\\u0080\\u200b\\u2028\\ufffe\\U0010ffff\"\n");

    ws::test::TempDir dir;
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    std::ofstream(state + "/format_version", std::ios::binary) << "99999999999\n";
    const Reply huge_format = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{\"state\":\"" + state + "\"}}\n");
    ASSERT_EQ(huge_format.exit, 0) << huge_format.err;
    EXPECT_NE(huge_format.out.find("{\"value\":99999999999,\"error\":\"state format 99999999999 is not supported by this release ("), std::string::npos);
    EXPECT_NE(huge_format.out.find("reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 99999999999\",\"refusal\":true}\n"), std::string::npos);

    std::ofstream(state + "/format_version", std::ios::binary | std::ios::trunc) << "\xC2\xA0" "1\n";
    const Reply nbsp_format = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{\"state\":\"" + state + "\"}}\n");
    ASSERT_EQ(nbsp_format.exit, 0) << nbsp_format.err;
    EXPECT_EQ(nbsp_format.out, "{\"value\":1}\n");

    std::ofstream(state + "/format_version", std::ios::binary | std::ios::trunc) << "\xE2\x80\xA8" "1\n";
    const Reply line_separator_format = helper("{\"group\":\"format\",\"config_path\":\"x\",\"config\":{\"state\":\"" + state + "\"}}\n");
    ASSERT_EQ(line_separator_format.exit, 0) << line_separator_format.err;
    EXPECT_EQ(line_separator_format.out, "{\"value\":1}\n");
}

} // namespace
