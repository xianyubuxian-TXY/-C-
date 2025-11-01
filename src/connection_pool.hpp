#ifndef CONNECTION_POOL_PURE_HPP
#define CONNECTION_POOL_PURE_HPP

#include <deque>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <exception>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include <functional>
#include <stdexcept>
#include <vector>
#include <algorithm>

// 命名空间：封装连接池相关组件，避免命名冲突
namespace xianyu{

/// @brief 连接池基础异常类（所有连接池相关异常的基类）
/// 继承std::exception，支持标准异常处理流程
struct ConnectionException: std::exception{
    std::string _msg; ///< 异常描述信息
    /// @brief 构造函数
    /// @param msg 异常详细描述
    ConnectionException(std::string msg): _msg(std::move(msg)){}
    /// @brief 获取异常描述（重写std::exception接口）
    /// @return 异常描述字符串（C风格）
    const char* what() const noexcept override{ return _msg.c_str();}
};

/// @brief 连接不可用异常（无空闲连接且池已满/超时，或连接池已关闭）
struct ConnectionUnavailable : ConnectionException {
    ConnectionUnavailable() : ConnectionException("No available connection") {}
 };

/// @brief 连接借出超时异常（等待空闲连接超过指定时间）
struct ConnectionTimeout : ConnectionException {
    /// @brief 构造函数
    /// @param timeout 超时时间（毫秒）
    ConnectionTimeout(std::chrono::milliseconds timeout)
        : ConnectionException("Borrow connection timeout (" + std::to_string(timeout.count()) + "ms)") {}
};

/// @brief 连接无效异常（健康检查未通过，或连接已失效）
struct ConnectionInvalid : ConnectionException {
    ConnectionInvalid() : ConnectionException("Connection is invalid") {}
};

/// @brief 健康检查策略接口（策略模式）
/// 支持自定义实现（如：带超时的健康检查、基于业务逻辑的检查）
class HealthCheckStrategy{
public:
    virtual ~HealthCheckStrategy()=default; ///< 虚析构，确保子类资源正确释放
    /// @brief 检查连接是否有效
    /// @param conn 待检查的连接（基类智能指针）
    /// @return true-连接有效，false-连接无效
    virtual bool check(const std::shared_ptr<class Connection>& conn)=0;
};

/// @brief 连接创建重试策略接口（策略模式）
/// 支持自定义实现（如：指数退避重试、固定间隔重试）
class RetryStrategy{
public:
    virtual ~RetryStrategy()=default; ///< 虚析构，确保子类资源正确释放
    /// @brief 判断是否需要继续重试
    /// @param retry_count 当前重试次数
    /// @param max_retry 最大允许重试次数
    /// @return true-继续重试，false-停止重试
    virtual bool retry(size_t retry_count,size_t max_retry)=0;
    /// @brief 获取重试间隔时间
    /// @param retry_count 当前重试次数（可根据次数调整间隔）
    /// @return 重试间隔（毫秒）
    virtual std::chrono::milliseconds get_interval(size_t retry_count) = 0;
};

/// @brief 连接抽象基类（所有具体连接的父类，如MySQLConnection、RedisConnection）
/// 继承std::enable_shared_from_this，支持从成员函数返回自身智能指针
class Connection: public std::enable_shared_from_this<Connection>{
public:
    /// @brief 构造函数：初始化连接最后使用时间（默认当前时间）
    Connection():_last_used(std::chrono::steady_clock::now()){}
    virtual ~Connection()=default; ///< 虚析构，确保子类资源正确释放
    /// @brief 纯虚函数：检查连接是否有效（子类必须实现具体逻辑）
    /// @return true-连接有效，false-连接无效
    virtual bool is_valid()=0;
    /// @brief 更新连接最后使用时间（归还连接时调用，避免被空闲超时回收）
    void update_last_used(){
        _last_used = std::chrono::steady_clock::now();
    }
    /// @brief 检查连接是否空闲超时
    /// @param timeout 空闲超时阈值（毫秒）
    /// @return true-已超时，false-未超时
    bool is_idle_timeout(std::chrono::milliseconds timeout) const{
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - _last_used) >= timeout;
    }
private:
    std::chrono::steady_clock::time_point _last_used; ///< 连接最后使用时间（用于空闲超时判断）
};

/// @brief 默认健康检查策略（直接调用Connection::is_valid()）
class DefaultHealthCheck:public HealthCheckStrategy{
public:
    /// @brief 检查连接有效性（默认实现：委托给连接自身的is_valid方法）
    /// @param conn 待检查的连接
    /// @return 连接的有效性（与conn->is_valid()结果一致）
    bool check(const std::shared_ptr<Connection>& conn) override{
        return conn->is_valid();
    }
};

/// @brief 默认重试策略（固定间隔重试）
class DefaultRetryStrategy : public RetryStrategy {
public:
    /// @brief 构造函数：指定固定重试间隔
    /// @param interval 每次重试的固定间隔（毫秒）
    DefaultRetryStrategy(std::chrono::milliseconds interval) : _interval(interval) {}
    /// @brief 判断是否继续重试（当前次数≤最大次数则继续）
    /// @param retry_count 当前重试次数
    /// @param max_retry 最大重试次数
    /// @return true-继续重试，false-停止重试
    bool retry(size_t retry_count, size_t max_retry) override {
        return retry_count <= max_retry;
    }
    /// @brief 获取重试间隔（固定间隔，忽略retry_count参数）
    /// @param retry_count 当前重试次数（未使用）
    /// @return 固定重试间隔
    std::chrono::milliseconds get_interval(size_t /*retry_count*/) override {
        return _interval;
    }
private:
    std::chrono::milliseconds _interval; ///< 固定重试间隔
};

/// @brief 连接工厂接口（工厂模式）：负责创建具体Connection实例
/// 子类需实现create()方法，封装具体连接的创建逻辑（如：MySQL连接的初始化）
class ConnectionFactory {
public:
    virtual ~ConnectionFactory() = default; ///< 虚析构，确保子类资源正确释放
    /// @brief 创建连接实例
    /// @return 新创建的连接（基类智能指针，自动管理生命周期）
    virtual std::shared_ptr<Connection> create() = 0;
};

/// @brief 连接守卫类（RAII机制）：自动归还连接，避免连接泄露
/// @tparam T 具体连接类型（必须是Connection的子类）
template<typename T>
class ConnectionGuard {
public:
    using Deleter = std::function<void(T*)>; ///< 连接归还回调函数类型（由ConnectionPool提供）
    /// @brief 构造函数：持有连接并绑定归还回调
    /// @param conn 待管理的连接（智能指针）
    /// @param deleter 归还回调函数（调用ConnectionPool::unborrow）
    ConnectionGuard(std::shared_ptr<T> conn, Deleter deleter)
        : _conn(std::move(conn)), _deleter(std::move(deleter)) {}
    /// @brief 析构函数：自动归还连接（核心RAII逻辑）
    /// 若持有有效连接，调用deleter回调归还到连接池
    ~ConnectionGuard() {
        if (_conn) {
            _deleter(_conn.get());
        }
    }
    /*禁用拷贝构造 / 拷贝赋值 → 避免重复归还的逻辑错误*/
    ConnectionGuard(const ConnectionGuard&) = delete;
    ConnectionGuard& operator=(const ConnectionGuard&) = delete;
    
    /*自定义：移动构造 / 移动赋值 → 支持临时对象的传递（如函数返回、对象转移），不影响使用灵活性。*/
    // 自定义移动构造：偷走 deleter 并置空对方，避免双重归还
    ConnectionGuard(ConnectionGuard&& other) noexcept
    : _conn(std::move(other._conn))
    , _deleter(std::move(other._deleter))
    {
        other._conn.reset();
        other._deleter = nullptr;
    }

    // 移动赋值：先归还旧连接，再转移新资源
    ConnectionGuard& operator=(ConnectionGuard&& other) noexcept {
        if (this != &other) {
            // 1. 归还旧连接
            if (_conn && _deleter) {
                _deleter(_conn.get());
            }

            // 2. 转移新资源
            _conn = std::move(other._conn);
            _deleter = std::move(other._deleter);

            // 3. 置空原对象
            other._conn.reset();
            other._deleter = nullptr;
        }
        return *this;
    }

    /// @brief 重载->运算符：支持直接调用连接的成员函数（如conn_guard->exec_sql()）
    T* operator->() const { return _conn.get(); }
    /// @brief 重载*运算符：支持解引用获取连接实例
    T& operator*() const { return *_conn.get(); }
    /// @brief 检查连接是否有效（是否持有非空连接）
    explicit operator bool() const { return static_cast<bool>(_conn); }
private:
   std::shared_ptr<T> _conn; ///< 持有管理的连接（智能指针）
   Deleter _deleter; ///< 连接归还回调函数（由ConnectionPool注入）
};

/// @brief 连接池配置结构体（所有可配置参数，支持灵活调整）
struct ConnectionPoolConfig {
    size_t min_approximate_pool_size = 5; //最小近似池大小（在5左右，可能会略高或略低）
    size_t max_approximate_pool_size = 20;//最大近似池大小（在20左右，可能会略高或略低）
    std::chrono::milliseconds borrow_timeout = std::chrono::seconds(3); ///< 连接借出超时时间（默认3秒）
    std::chrono::milliseconds health_check_interval = std::chrono::seconds(30); ///< 健康检查间隔（默认30秒）
    size_t create_retry_count = 3; ///< 连接创建失败后的重试次数（默认3次）
    std::chrono::milliseconds retry_interval = std::chrono::milliseconds(500); ///< 重试间隔（默认500毫秒）
    std::chrono::milliseconds idle_timeout = std::chrono::minutes(5); ///< 连接空闲超时时间（默认5分钟）
};

/// @brief 连接池监控指标结构体（统计关键运行数据，便于线上排查）
/// 所有指标均为原子类型，支持多线程并发读写
struct ConnectionPoolMetrics {
    std::atomic<size_t> borrow_count{0}; ///< 成功借出连接总数
    std::atomic<size_t> return_count{0}; ///< 成功归还连接总数
    std::atomic<size_t> timeout_count{0}; ///< 借出超时总数
    std::atomic<size_t> create_fail_count{0}; ///< 连接创建失败总数（含重试失败）
    std::atomic<size_t> invalid_count{0}; ///< 无效连接总数（健康检查未通过）
    std::atomic<size_t> idle_recycle_count{0}; ///< 空闲超时回收连接总数
    std::atomic<size_t> abandoned_count{0}; ///< 泄露连接回收总数
};

/// @brief 连接池核心类（模板类，支持任意Connection子类）
/// @tparam T 具体连接类型（必须是Connection的子类，编译期通过static_assert检查）
template<typename T>
class ConnectionPool{
    // 静态断言：确保T是Connection的子类，编译期检查类型合法性
    static_assert(std::is_base_of<Connection,T>::value, 
                  "T must inherit from Connection");
public:
    using Config = ConnectionPoolConfig; ///< 配置类型别名
    using Metrics = ConnectionPoolMetrics; ///< 监控指标类型别名
    /// @brief 构造函数：初始化连接池，创建最小连接数，启动健康检查线程
    /// @param config 连接池配置
    /// @param factory 连接工厂（创建具体连接实例）
    /// @param health_check 健康检查策略（默认使用DefaultHealthCheck）
    /// @param retry_strategy 重试策略（默认使用DefaultRetryStrategy）
    ConnectionPool(Config config,
                    std::shared_ptr<ConnectionFactory> factory,
                    std::shared_ptr<HealthCheckStrategy> health_check   = std::make_shared<DefaultHealthCheck>(),
                    std::shared_ptr<RetryStrategy> retry_strategy       = std::make_shared<DefaultRetryStrategy>(Config().retry_interval))
        : _config(std::move(config))
        , _factory(std::move(factory))
        , _health_check(std::move(health_check))
        , _retry_strategy(std::move(retry_strategy))
        , _shutdown(false)
    {
        init_min_connections(); // 第一步：先初始化最小连接数（持有锁，线程安全）
        _health_check_thread = std::thread(&ConnectionPool::health_check_loop, this); // 第二步：启动健康检查线程（所有变量已初始化）
    }
    /// @brief 析构函数：关闭连接池，回收资源，等待健康检查线程退出
    ~ConnectionPool(){
        shutdown(true);
        if(_health_check_thread.joinable()){
            _health_check_thread.join();
        }
    }
    /// @brief 关闭连接池
    /// @param wait 是否等待借出的连接归还（true-优雅关闭，false-强制关闭）
    /// @param timeout 等待超时时间（仅wait=true时生效，默认10秒）
    void shutdown(bool wait=true, std::chrono::milliseconds timeout=std::chrono::seconds(10)){
        {
            std::lock_guard<std::mutex> lk(_mutex);
            if(_shutdown) return;
            _shutdown = true;
        }
        _cond.notify_all();
        if(wait){
            auto start = std::chrono::steady_clock::now();
            while(true){
                {
                    std::lock_guard<std::mutex> lk(_mutex);
                    if(_borrowed.empty()) break;
                }
                if(std::chrono::steady_clock::now() - start > timeout){
                    std::cerr << "ConnectionPool: Graceful shutdown timeout, forcing close\n";
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        {
            std::lock_guard<std::mutex> lk(_mutex);
            _pool.clear();
            _borrowed.clear();
        }
    }
    /// @brief 借出连接（使用默认超时时间，从配置中读取）
    /// @return 连接守卫（RAII自动归还）
    ConnectionGuard<T> borrow() {
        return borrow(_config.borrow_timeout);
    }
    /// @brief 借出连接（指定超时时间）
    /// @param timeout 借出超时时间（毫秒）
    /// @return 连接守卫（RAII自动归还）
    /// @throws ConnectionUnavailable 连接池已关闭
    /// @throws ConnectionTimeout 借出超时（无空闲连接且池已满）
    ConnectionGuard<T> borrow(std::chrono::milliseconds timeout){
        auto conn = borrow_raw(timeout);
        return ConnectionGuard<T>(conn, [this](T* ptr){
            if(ptr) this->unborrow(ptr->shared_from_this());
        });
    }
    /// @brief 连接池状态结构体（当前空闲/借出/总连接数）
    struct Stats {
        size_t idle_count; ///< 空闲连接数（在_pool中）
        size_t borrowed_count; ///< 已借出连接数（在_borrowed中）
        size_t total_count; ///< 总连接数（idle_count + borrowed_count）
    };
    /// @brief 获取当前连接池状态（线程安全）
    /// @return 状态结构体（idle_count/borrowed_count/total_count）
    Stats get_stats() {
        std::lock_guard<std::mutex> lk(_mutex);
        return { _pool.size(), _borrowed.size(), _pool.size() + _borrowed.size() };
    }
    /// @brief 获取连接池监控指标（线程安全）
    /// @return 监控指标常量引用（避免拷贝，不允许外部修改）
    const Metrics& get_metrics() const noexcept { return _metrics; }
private:
    /// @brief 初始化最小连接数（构造函数中调用）
    void init_min_connections(){
        //需要加锁，因为_health_check_thread线程可能已开启
        std::lock_guard<std::mutex> lk(_mutex);
        for(size_t i=0; i<_config.min_approximate_pool_size; ++i){
            try{
                auto conn = create_connection();
                _pool.push_back(conn);
            }catch (const std::exception& e){
                std::cerr << "ConnectionPool: init connection failed: " << e.what() << "\n";
                _metrics.create_fail_count++;
            }
        }
    }

    /// @brief 内部核心借出逻辑（被borrow()调用）
    /// @param timeout 借出超时时间（毫秒）
    /// @return 成功借出的连接（具体类型智能指针）
    /// @throws ConnectionUnavailable 连接池已关闭
    /// @throws ConnectionTimeout 借出超时
    std::shared_ptr<T> borrow_raw(std::chrono::milliseconds timeout) {
        //使用std::unique_lock<std::mutex>：避免在创建连接时长时间占用锁，减少锁的粒度
        std::unique_lock<std::mutex> lk(_mutex);
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        while (true) {
            // 1. 优先检查连接池关闭状态，避免无效操作
            if (_shutdown) {
                throw ConnectionUnavailable();
            }

            // 2. 尝试复用空闲连接
            if (!_pool.empty()) {
                auto conn_base = _pool.front();  // 基类shared_ptr（与_pool类型一致）
                _pool.pop_front();

                // 转换为派生类指针并检查健康状态
                auto conn = std::static_pointer_cast<T>(conn_base);
                if (_health_check->check(conn)) {
                    _borrowed.insert(conn_base);  // 插入基类指针（确保与_unborrow删除时一致）
                    _metrics.borrow_count++;      // 仅成功借出时统计
                    return conn;
                }

                // 无效连接
                _metrics.invalid_count++;
                lk.unlock();
                add_connection(1);
                lk.lock();
                continue;
            }

            // 3. “池未满且无空闲连接”：创建新连接——>避免突然有大量线程申请连接，连接不够的情况
            const size_t total = _pool.size() + _borrowed.size();
            if (total < _config.max_approximate_pool_size) {
                lk.unlock(); //解锁，避免与add_connection重复加锁
                add_connection(1);
                lk.lock(); //加锁
                continue;
            }

            // 4. 无空闲且池已满，等待超时
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                _metrics.timeout_count++;
                throw ConnectionTimeout(timeout);
            }

            // 等待唤醒或超时（虚假唤醒由循环重新检查状态处理）
            if (_cond.wait_until(lk, deadline) == std::cv_status::timeout) {
                _metrics.timeout_count++;
                throw ConnectionTimeout(timeout);
            }
        }
    }

    /// @brief 归还连接（由ConnectionGuard的析构函数回调调用）
    /// @param conn_base 待归还的连接（基类指针，与_borrowed类型一致）
    void unborrow(const std::shared_ptr<Connection>& conn_base) {
        std::unique_lock<std::mutex> lk(_mutex);
        if (_shutdown) return;  // 关闭后不处理归还

        // 从借出集合移除（基类指针匹配，确保能找到）
        auto it = _borrowed.find(conn_base);
        if (it == _borrowed.end()) {
            return;  // 防御性处理：避免重复归还
        }
        _borrowed.erase(it);

        // 检查连接有效性：无效丢弃，并创建新连接来维持数量
        if (!_health_check->check(conn_base)) {
            _metrics.invalid_count++;
            lk.unlock();
            add_connection(1);
            return;
        }
        
        // 有效连接放回池，唤醒等待线程
        conn_base->update_last_used();
        _pool.push_back(conn_base);
        _metrics.return_count++;
        _cond.notify_one();  // 关键：通知等待的borrow线程
    }

    //因为创建连接有“重试机制”，所以在创建连接时最好“释放锁”，避免长时间占用锁
    /// @brief 创建单个连接（带重试机制）
    /// @return 新创建的连接（基类智能指针）
    /// @throws ConnectionException 重试多次后仍创建失败
    std::shared_ptr<Connection> create_connection(){
        size_t retry = 0;
        while(_retry_strategy->retry(retry, _config.create_retry_count)){
            try{
                return _factory->create();
            }catch(const std::exception& e){
                std::cerr << "ConnectionPool: create failed (retry " << retry << "): " << e.what() << "\n";
                std::this_thread::sleep_for(_retry_strategy->get_interval(retry));
                _metrics.create_fail_count++;
                retry++;
            }
        }
        throw ConnectionException("Create connection failed after retries");
    }

    /// @brief 向_pool中增加连接（“本函数自行上锁并唤醒等待”）
    /// @param nums 需要添加的连接数
    void add_connection(int nums) {
        std::deque<std::shared_ptr<Connection>> tmpDeque;
        try {
            for(int i=0;i<nums;++i){
                tmpDeque.push_back(create_connection());
            }

            //创建完成后再加锁：减小锁的粒度
            std::lock_guard<std::mutex> lk(_mutex);
            // 仅当池未满时才加入新连接(避免无限增加)
            int tmpDequeSize=tmpDeque.size();
            if(tmpDequeSize==0 || _pool.size()+_borrowed.size()>=_config.max_approximate_pool_size) return;
            for(int i=0;i<tmpDequeSize;++i)
            {
                _pool.push_back(tmpDeque.front());
                tmpDeque.pop_front();
            }
            if(tmpDequeSize==1) _cond.notify_one();
            else _cond.notify_all();
        } catch (const std::exception& e) {
            //避免某个连接创建失败，导致之前创建的连接都失效
            std::lock_guard<std::mutex> lk(_mutex);
            // 仅当池未满时才加入新连接(避免无限增加)
            int tmpDequeSize=tmpDeque.size();
            if(tmpDequeSize==0 || _pool.size()+_borrowed.size()>=_config.max_approximate_pool_size) return;
            for(int i=0;i<tmpDequeSize;++i)
            {
                _pool.push_back(tmpDeque.front());
                tmpDeque.pop_front();
            }
            if(tmpDequeSize==1) _cond.notify_one();
            else _cond.notify_all();
            std::cerr << "ConnectionPool: add connection appear failed: " << e.what() << "\n";
        }
    }

    /// @brief 从_borrow中清理被丢弃的连接
    /// @return 返回被清除的连接数量,用于在调用者health_check_loop内增加相应连接到_pool中
    int recycle_abandoned(){
        int abandoned_nums=0;
        for (auto it = _borrowed.begin(); it != _borrowed.end(); ) {
            if (it->unique()) {
                //无效丢弃
                it = _borrowed.erase(it);
                abandoned_nums++;
            } else {
                ++it;
            }
        }
        _metrics.abandoned_count+=abandoned_nums;
        return abandoned_nums;
    }

    /// @brief 健康检查线程循环（定期清理无效/超时连接，补充连接）
    void health_check_loop(){
        while(!_shutdown.load()){
            std::unique_lock<std::mutex> lk(_mutex);
            if(_shutdown.load()) break;
            ///需要补充的总连接数（非健康+在_borrow中被丢弃）
            size_t needAddSumConn=0;
            ///检查_pool中非健康或长期空闲的连接
            for(auto it = _pool.begin(); it != _pool.end(); ){
                auto conn = *it;
                if(!_health_check->check(conn) || conn->is_idle_timeout(_config.idle_timeout)){
                    if(conn->is_idle_timeout(_config.idle_timeout)){
                        _metrics.idle_recycle_count++;
                    } else {
                        _metrics.invalid_count++;
                        needAddSumConn++;
                    }
                    it = _pool.erase(it);
                }else{
                    ++it;
                }
            }

            needAddSumConn+=recycle_abandoned();
            //增加后的连接数至少近似为min_approximate_pool_size
            needAddSumConn=std::max(needAddSumConn,_config.min_approximate_pool_size-_pool.size());
            //增加后的连接数量最大近似为max_approximate_pool_size
            needAddSumConn=std::min(needAddSumConn,_config.max_approximate_pool_size-_pool.size());
            lk.unlock();
            add_connection(needAddSumConn);

            std::this_thread::sleep_for(_config.health_check_interval);
        }
    }
    Config                                          _config; ///< 连接池配置
    std::shared_ptr<ConnectionFactory>              _factory; ///< 连接工厂（创建具体连接）
    std::shared_ptr<HealthCheckStrategy>            _health_check; ///< 健康检查策略
    std::shared_ptr<RetryStrategy>                  _retry_strategy; ///< 连接创建重试策略
    std::deque<std::shared_ptr<Connection>>         _pool; ///< 空闲连接队列（FIFO，双端操作高效）
    std::unordered_set<std::shared_ptr<Connection>> _borrowed; ///< 已借出连接集合（O(1)插入/删除/查找）
    std::mutex                                      _mutex; ///< 互斥锁（保护共享资源：_pool/_borrowed等）
    std::condition_variable                         _cond; ///< 条件变量（用于线程等待/唤醒）
    std::thread                                     _health_check_thread; ///< 健康检查线程
    std::atomic<bool>                               _shutdown; ///< 连接池关闭标记（原子类型，线程安全）
    Metrics                                         _metrics; ///< 连接池监控指标
};

}

#endif