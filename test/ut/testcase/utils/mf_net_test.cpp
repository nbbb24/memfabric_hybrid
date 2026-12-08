/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * MemFabric_Hybrid is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>

#include <gtest/gtest.h>

#include "mf_net.h"

using namespace ock::mf;

// 被 listening socket 占住的端口报 IN_USE；释放后立即可绑，说明探测自身不会留下 TIME_WAIT。
TEST(MfNetTest, ProbeTcpPortDetectsOccupiedPort)
{
    auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(fd, 1), 0);
    socklen_t addrLen = sizeof(addr);
    ASSERT_EQ(::getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &addrLen), 0);
    const auto port = ntohs(addr.sin_port);

    int probeErrno = 0;
    EXPECT_EQ(ProbeTcpPort("127.0.0.1", port, probeErrno), TcpPortProbe::IN_USE);
    ::close(fd);
    EXPECT_EQ(ProbeTcpPort("127.0.0.1", port, probeErrno), TcpPortProbe::BINDABLE);
}

// 本机未配置的地址不可绑，必须报 UNAVAILABLE 并带 errno，而不是被当成“端口被占”去顺延。
TEST(MfNetTest, ProbeTcpPortReportsUnbindableAddress)
{
    int probeErrno = 0;
    EXPECT_EQ(ProbeTcpPort("192.0.2.1", 2048, probeErrno), TcpPortProbe::UNAVAILABLE);
    EXPECT_EQ(probeErrno, EADDRNOTAVAIL);
}

TEST(MfNetTest, ProbeTcpPortReportsInvalidIp)
{
    int probeErrno = 0;
    EXPECT_EQ(ProbeTcpPort("not-an-ip", 2048, probeErrno), TcpPortProbe::UNAVAILABLE);
    EXPECT_NE(probeErrno, 0);
}
