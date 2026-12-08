/********************************************************************************
 * Copyright (c) 2026 Contributors to the Eclipse Foundation
 *
 * See the NOTICE file(s) distributed with this work for additional
 * information regarding copyright ownership.
 *
 * This program and the accompanying materials are made available under the
 * terms of the Apache License Version 2.0 which is available at
 * https://www.apache.org/licenses/LICENSE-2.0
 *
 * SPDX-License-Identifier: Apache-2.0
 ********************************************************************************/

#include "score/mw/launch_manager/alive_monitor/details/ipc/socket.hpp"

#include <gtest/gtest.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <string>

namespace
{

// errno value to inject per system call, 0 disables the injection
struct Faults
{
    int shm_unlink_errno{0};
    int shm_create_errno{0};
    int shm_connect_errno{0};
    int ftruncate_errno{0};
    int mmap_errno{0};
};

Faults g_faults;

template <typename Fn>
Fn nextSymbol(const char* name)
{
    return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
}

}  // namespace

// Interposed libc functions: the executable's definitions take precedence over libc's.
extern "C" {

int shm_unlink(const char* name)
{
    if (g_faults.shm_unlink_errno != 0)
    {
        errno = g_faults.shm_unlink_errno;
        return -1;
    }
    return nextSymbol<int (*)(const char*)>("shm_unlink")(name);
}

int shm_open(const char* name, int oflag, mode_t mode)
{
    if (g_faults.shm_create_errno != 0 && (oflag & O_CREAT) != 0)
    {
        errno = g_faults.shm_create_errno;
        return -1;
    }
    if (g_faults.shm_connect_errno != 0 && (oflag & O_RDWR) != 0 && (oflag & O_CREAT) == 0)
    {
        errno = g_faults.shm_connect_errno;
        return -1;
    }
    return nextSymbol<int (*)(const char*, int, mode_t)>("shm_open")(name, oflag, mode);
}

int ftruncate(int fd, off_t length)
{
    if (g_faults.ftruncate_errno != 0)
    {
        errno = g_faults.ftruncate_errno;
        return -1;
    }
    return nextSymbol<int (*)(int, off_t)>("ftruncate")(fd, length);
}

void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    if (g_faults.mmap_errno != 0)
    {
        errno = g_faults.mmap_errno;
        return MAP_FAILED;
    }
    return nextSymbol<void* (*)(void*, size_t, int, int, int, off_t)>("mmap")(addr, length, prot, flags, fd, offset);
}
}

namespace score::mw::lifecycle::internal::saf::ipc
{

namespace
{

struct Item
{
    explicit Item(std::uint64_t v = 0U) noexcept : value(v) {}
    std::uint64_t value;
};

using TestSocket = Socket<sizeof(Item), 4U>;

class SocketTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        g_faults = Faults{};
        name_ = "socket_ut_" + std::to_string(::getpid());
        shm_unlink(("/" + name_).c_str());
    }
    void TearDown() override
    {
        g_faults = Faults{};
        shm_unlink(("/" + name_).c_str());
    }
    std::string name_;
};

TEST_F(SocketTest, CreateAddsLeadingSlashAndConnectWorks)
{
    RecordProperty("Description", "Names without a leading slash get one; a client can connect and exchange data.");
    RecordProperty("DerivationTechnique", "equivalence-classes");
    TestSocket server;
    TestSocket client;
    ASSERT_EQ(server.create(name_.c_str(), 0600), ReturnCode::kOk);
    EXPECT_EQ(server.getName(), "/" + name_);
    ASSERT_EQ(client.connect(name_.c_str()), ReturnCode::kOk);
    Item in(42U);
    Item out{};
    EXPECT_EQ(client.trySend(in), ReturnCode::kOk);
    EXPECT_EQ(server.tryReceive(out), ReturnCode::kOk);
    EXPECT_EQ(out.value, 42U);
}

TEST_F(SocketTest, CreateReplacesStaleSharedMemory)
{
    RecordProperty("Description", "An already existing shared memory object is unlinked and recreated.");
    RecordProperty("DerivationTechnique", "equivalence-classes");
    TestSocket stale;
    TestSocket fresh;
    ASSERT_EQ(stale.create(("/" + name_).c_str(), 0600), ReturnCode::kOk);
    EXPECT_EQ(fresh.create(("/" + name_).c_str(), 0600), ReturnCode::kOk);
}

TEST_F(SocketTest, CreateReportsUnlinkFailure)
{
    RecordProperty("Description", "A failing unlink of stale shared memory maps EACCES to kPermissionDenied.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket stale;
    ASSERT_EQ(stale.create(name_.c_str(), 0600), ReturnCode::kOk);
    TestSocket fresh;
    g_faults.shm_unlink_errno = EACCES;
    EXPECT_EQ(fresh.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.shm_unlink_errno = EIO;
    EXPECT_EQ(fresh.create(name_.c_str(), 0600), ReturnCode::kError);
    g_faults.shm_unlink_errno = 0;
}

TEST_F(SocketTest, CreateReportsOpenFailure)
{
    RecordProperty("Description", "A failing shm_open maps EACCES to kPermissionDenied, others to kError.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket socket;
    g_faults.shm_create_errno = EACCES;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.shm_create_errno = ENOMEM;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kError);
}

TEST_F(SocketTest, CreateReportsTruncateFailure)
{
    RecordProperty("Description", "A failing ftruncate maps EACCES/EPERM to kPermissionDenied, others to kError.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket socket;
    g_faults.ftruncate_errno = EACCES;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.ftruncate_errno = EPERM;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.ftruncate_errno = EINVAL;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kError);
}

TEST_F(SocketTest, CreateReportsMmapFailure)
{
    RecordProperty("Description", "A failing mmap maps EACCES/EPERM to kPermissionDenied, others to kError.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket socket;
    g_faults.mmap_errno = EACCES;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.mmap_errno = EPERM;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kPermissionDenied);
    g_faults.mmap_errno = ENOMEM;
    EXPECT_EQ(socket.create(name_.c_str(), 0600), ReturnCode::kError);
}

TEST_F(SocketTest, ConnectReportsOpenFailure)
{
    RecordProperty("Description", "Connecting to a missing or inaccessible shared memory fails.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket socket;
    EXPECT_EQ(socket.connect(name_.c_str()), ReturnCode::kError);
    EXPECT_EQ(socket.connect(""), ReturnCode::kError);
}

TEST_F(SocketTest, ConnectReportsPermissionDeniedOnOpen)
{
    RecordProperty("Description", "A shm_open failing with EACCES during connect maps to kPermissionDenied.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket client;
    g_faults.shm_connect_errno = EACCES;
    EXPECT_EQ(client.connect(name_.c_str()), ReturnCode::kPermissionDenied);
}

TEST_F(SocketTest, ConnectReportsMmapFailure)
{
    RecordProperty("Description", "A failing mmap during connect maps EACCES/EPERM to kPermissionDenied.");
    RecordProperty("DerivationTechnique", "error-guessing");
    TestSocket server;
    ASSERT_EQ(server.create(name_.c_str(), 0600), ReturnCode::kOk);
    TestSocket client;
    g_faults.mmap_errno = EACCES;
    EXPECT_EQ(client.connect(name_.c_str()), ReturnCode::kPermissionDenied);
    g_faults.mmap_errno = EPERM;
    EXPECT_EQ(client.connect(name_.c_str()), ReturnCode::kPermissionDenied);
    g_faults.mmap_errno = ENOMEM;
    EXPECT_EQ(client.connect(name_.c_str()), ReturnCode::kError);
}

TEST_F(SocketTest, ConnectRejectsUninitializedBuffer)
{
    RecordProperty("Description", "Connecting to shared memory that the server never initialized fails.");
    RecordProperty("DerivationTechnique", "error-guessing");
    const std::string shm_name = "/" + name_;
    const int fd = shm_open(shm_name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(ftruncate(fd, sizeof(RingBuffer<4U, sizeof(Item)>)), 0);
    ::close(fd);
    TestSocket client;
    EXPECT_EQ(client.connect(name_.c_str()), ReturnCode::kError);
}

TEST_F(SocketTest, ConnectedSocketSupportsEmplacePeekPopAndOverflow)
{
    RecordProperty("Description", "Emplace, peek, pop and overflow flag work on a connected socket and report empty-queue errors.");
    RecordProperty("DerivationTechnique", "equivalence-classes");
    TestSocket server;
    ASSERT_EQ(server.create(name_.c_str(), 0600), ReturnCode::kOk);
    Item* peeked{};
    EXPECT_FALSE(server.getOverflowFlag(true));
    EXPECT_EQ(server.tryPeek(peeked), ReturnCode::kQueueEmpty);
    EXPECT_EQ(server.tryPop(), ReturnCode::kError);
    ASSERT_EQ(server.trySendEmplace<Item>(7U), ReturnCode::kOk);
    ASSERT_EQ(server.tryPeek(peeked), ReturnCode::kOk);
    ASSERT_NE(peeked, nullptr);
    EXPECT_EQ(peeked->value, 7U);
    // A payload type of a different size than the stored element is rejected
    std::uint32_t* wrong_type{};
    EXPECT_EQ(server.tryPeek(wrong_type), ReturnCode::kError);
    EXPECT_EQ(server.tryPop(), ReturnCode::kOk);
    Item out{};
    EXPECT_EQ(server.tryReceive(out), ReturnCode::kQueueEmpty);
}

TEST_F(SocketTest, UnconnectedSocketRejectsOperations)
{
    RecordProperty("Description", "Operations on a socket without a mapped buffer fail.");
    RecordProperty("DerivationTechnique", "boundary-values");
    TestSocket socket;
    Item item{};
    Item* peeked{};
    EXPECT_EQ(socket.tryReceive(item), ReturnCode::kQueueStateCorrupt);
    EXPECT_EQ(socket.trySend(item), ReturnCode::kError);
    EXPECT_EQ(socket.tryPeek(peeked), ReturnCode::kError);
    EXPECT_EQ(socket.tryPop(), ReturnCode::kError);
    EXPECT_EQ(socket.trySendEmplace<Item>(1U), ReturnCode::kError);
    EXPECT_FALSE(socket.getOverflowFlag());
}

}  // namespace

}  // namespace score::mw::lifecycle::internal::saf::ipc
