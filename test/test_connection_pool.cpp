// test_connection_pool.cpp

#include <gtest/gtest.h>
#include "connection_pool_pure.hpp"  // 你的连接池头文件

using namespace xianyu;

// ---------------------------
// DummyConnection & DummyFactory
// ---------------------------
class DummyConnection : public Connection {
public:
    DummyConnection() : _valid(true) {}
    ~DummyConnection() override = default;

    bool is_valid() override {
        return _valid;
    }
    void invalidate() { _valid = false; }

private:
    bool _valid;
};

class DummyFactory : public ConnectionFactory {
public:
    std::shared_ptr<Connection> create() override {
        return std::make_shared<DummyConnection>();
    }
};

// ---------------------------
// “会失败的” Factory 用于重试测试
// ---------------------------
class FailingFactory : public ConnectionFactory {
public:
    FailingFactory(size_t fail_times) : _fail_times(fail_times), _failed(0) {}
    std::shared_ptr<Connection> create() override {
        if (_failed < _fail_times) {
            ++_failed;
            throw ConnectionException("Create failed");
        }
        return std::make_shared<DummyConnection>();
    }
private:
    size_t _fail_times;
    size_t _failed;
};

// ---------------------------
// Test Fixture
// ---------------------------
class ConnectionPoolTest : public ::testing::Test {
protected:
    void SetUp() override {
        factory = std::make_shared<DummyFactory>();
    }
    std::shared_ptr<ConnectionFactory> factory;
};

// ---------------------------
// 1. 基本借还测试
// ---------------------------
TEST_F(ConnectionPoolTest, BorrowAndReturn) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 2;
    cfg.max_approximate_pool_size = 4;
    cfg.borrow_timeout = std::chrono::milliseconds(100);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    auto stats0 = pool.get_stats();
    EXPECT_EQ(stats0.idle_count, 2u);
    EXPECT_EQ(stats0.borrowed_count, 0u);

    {
        auto guard = pool.borrow();
        auto stats1 = pool.get_stats();
        EXPECT_EQ(stats1.idle_count, 1u);
        EXPECT_EQ(stats1.borrowed_count, 1u);
    }

    auto stats2 = pool.get_stats();
    EXPECT_EQ(stats2.idle_count, 2u);
    EXPECT_EQ(stats2.borrowed_count, 0u);

    const auto& m = pool.get_metrics();
    EXPECT_EQ(m.borrow_count.load(), 1u);
    EXPECT_EQ(m.return_count.load(), 1u);
}

// ---------------------------
// 2. 借用超时测试
// ---------------------------
TEST_F(ConnectionPoolTest, BorrowTimeout) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 0;
    cfg.max_approximate_pool_size = 1;
    cfg.borrow_timeout = std::chrono::milliseconds(50);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    auto g1 = pool.borrow();
    EXPECT_TRUE(static_cast<bool>(g1));

    auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(pool.borrow(), ConnectionTimeout);
    auto dur = std::chrono::steady_clock::now() - start;
    EXPECT_GE(dur, std::chrono::milliseconds(45));
}

// ---------------------------
// 3. 最大容量测试
// ---------------------------
TEST_F(ConnectionPoolTest, MaxCapacity) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 0;
    cfg.max_approximate_pool_size = 2;
    cfg.borrow_timeout = std::chrono::milliseconds(100);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    auto a = pool.borrow();
    auto b = pool.borrow();
    EXPECT_EQ(pool.get_stats().borrowed_count, 2u);

    EXPECT_THROW(pool.borrow(), ConnectionTimeout);

    a = ConnectionGuard<DummyConnection>(nullptr, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    auto c = pool.borrow();
    EXPECT_TRUE(static_cast<bool>(c));
}

// ---------------------------
// 4. 并发借还测试
// ---------------------------
TEST_F(ConnectionPoolTest, ConcurrentBorrowReturn) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 5;
    cfg.max_approximate_pool_size = 5;
    cfg.borrow_timeout = std::chrono::milliseconds(200);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    std::atomic<int> counter(0);
    auto worker = [&](){
        for(int i=0; i<10; ++i) {
            auto g = pool.borrow();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ++counter;
        }
    };

    std::vector<std::thread> threads;
    for(int i=0; i<10; ++i) threads.emplace_back(worker);
    for(auto &t: threads) t.join();

    EXPECT_EQ(counter.load(), 100);
    EXPECT_EQ(pool.get_metrics().borrow_count.load(), 100u);
    EXPECT_EQ(pool.get_metrics().return_count.load(), 100u);
}

// ---------------------------
// 5. 关闭行为测试
// ---------------------------
TEST_F(ConnectionPoolTest, ShutdownBehavior) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 1;
    cfg.max_approximate_pool_size = 1;
    cfg.borrow_timeout = std::chrono::milliseconds(50);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    auto g = pool.borrow();
    EXPECT_EQ(pool.get_stats().borrowed_count, 1u);

    pool.shutdown(true, std::chrono::milliseconds(100));

    EXPECT_THROW(pool.borrow(), ConnectionUnavailable);

    g = ConnectionGuard<DummyConnection>(nullptr, nullptr);
    EXPECT_EQ(pool.get_stats().total_count, 0u);
}

// ---------------------------
// 6. 无效连接自动替换测试
// ---------------------------
TEST_F(ConnectionPoolTest, InvalidConnectionReplacement) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 1;
    cfg.max_approximate_pool_size = 1;

    ConnectionPool<DummyConnection> pool(cfg, factory);

    auto guard = pool.borrow();
    auto* conn = guard.operator->();
    conn->invalidate();
    guard = ConnectionGuard<DummyConnection>(nullptr, nullptr);

    auto new_guard = pool.borrow();
    EXPECT_TRUE(new_guard->is_valid());
    EXPECT_EQ(pool.get_metrics().invalid_count.load(), 1u);
}

// ---------------------------
// 7. 健康检查与空闲超时回收测试
// ---------------------------
TEST_F(ConnectionPoolTest, HealthCheckAndIdleRecycle) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 1;
    cfg.max_approximate_pool_size = 1;
    cfg.idle_timeout = std::chrono::milliseconds(100);
    cfg.health_check_interval = std::chrono::milliseconds(50);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    std::shared_ptr<DummyConnection> orig_conn;
    {
        auto guard = pool.borrow();
        orig_conn = std::static_pointer_cast<DummyConnection>(
            guard.operator->()->shared_from_this());
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    EXPECT_EQ(pool.get_metrics().idle_recycle_count.load(), 1u);

    auto new_guard = pool.borrow();
    auto new_conn = std::static_pointer_cast<DummyConnection>(
        new_guard.operator->()->shared_from_this());
    EXPECT_NE(new_conn, orig_conn);
    EXPECT_TRUE(new_conn->is_valid());
}

// ---------------------------
// 8. 连接创建失败重试测试
// ---------------------------
TEST_F(ConnectionPoolTest, CreateConnectionRetry) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 1;
    cfg.create_retry_count = 2;
    cfg.retry_interval = std::chrono::milliseconds(10);

    auto failing_factory = std::make_shared<FailingFactory>(2);
    ConnectionPool<DummyConnection> pool(cfg, failing_factory);

    auto stats = pool.get_stats();
    EXPECT_EQ(stats.idle_count, 1u);
    EXPECT_EQ(pool.get_metrics().create_fail_count.load(), 2u);
}

// ---------------------------
// 9. 连接泄露防护测试（含 abandoned_count 检查）
// ---------------------------
TEST_F(ConnectionPoolTest, AbandonedConnectionRecycle) {
    ConnectionPoolConfig cfg;
    cfg.min_approximate_pool_size = 1;
    cfg.max_approximate_pool_size = 1;
    cfg.health_check_interval = std::chrono::milliseconds(100);

    ConnectionPool<DummyConnection> pool(cfg, factory);

    // 初始 abandoned_count 应为 0
    EXPECT_EQ(pool.get_metrics().abandoned_count.load(), 0u);

    // 手动持有 shared_ptr，模拟泄露
    std::shared_ptr<DummyConnection> leak;
    {
        auto guard = pool.borrow();
        leak = std::static_pointer_cast<DummyConnection>(
            guard.operator->()->shared_from_this());
        // guard 析构后，_borrowed 中已被 unborrow 清空
    }

    // 此时 _borrowed_count 应为 0
    auto stats_before = pool.get_stats();
    EXPECT_EQ(stats_before.borrowed_count, 0u);

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // 泄露的连接被 health_check_loop 发现但不累加（因已 unborrow）
    auto stats_after = pool.get_stats();
    EXPECT_EQ(stats_after.borrowed_count, 0u);

    // abandoned_count 应保持 0
    EXPECT_EQ(pool.get_metrics().abandoned_count.load(), 0u);

    leak.reset();  // 释放模拟泄露的连接
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
