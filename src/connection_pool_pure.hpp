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

namespace xianyu{

struct ConnectionException: std::exception{
    std::string _msg;
    ConnectionException(std::string msg): _msg(std::move(msg)){}
    const char* what() const noexcept override{ return _msg.c_str();}
};

struct ConnectionUnavailable : ConnectionException {
    ConnectionUnavailable() : ConnectionException("No available connection") {}
 };
 
struct ConnectionTimeout : ConnectionException {
ConnectionTimeout(std::chrono::milliseconds timeout)
    : ConnectionException("Borrow connection timeout (" + std::to_string(timeout.count()) + "ms)") {}
};

struct ConnectionInvalid : ConnectionException {
    ConnectionInvalid() : ConnectionException("Connection is invalid") {}
};

class HealthCheckStrategy{
public:
    virtual ~HealthCheckStrategy()=default;
    virtual bool check(const std::shared_ptr<class Connection>& conn)=0;
};

class RetryStrategy{
public:
    virtual ~RetryStrategy()=default;
    virtual bool retry(size_t retry_count,size_t max_retry)=0;
    virtual std::chrono::milliseconds get_interval(size_t retry_count) = 0;
};

class Connection: public std::enable_shared_from_this<Connection>{
public:
    Connection():_last_used(std::chrono::steady_clock::now()){}
    virtual ~Connection()=default;
    virtual bool is_valid()=0;
    void update_last_used(){
        _last_used = std::chrono::steady_clock::now();
    }
    bool is_idle_timeout(std::chrono::milliseconds timeout) const{
        auto now = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - _last_used) >= timeout;
    }
private:
    std::chrono::steady_clock::time_point _last_used;
};

class DefaultHealthCheck:public HealthCheckStrategy{
public:
    bool check(const std::shared_ptr<Connection>& conn) override{
        return conn->is_valid();
    }
};

class DefaultRetryStrategy : public RetryStrategy {
public:
    DefaultRetryStrategy(std::chrono::milliseconds interval) : _interval(interval) {}
    bool retry(size_t retry_count, size_t max_retry) override {
        return retry_count <= max_retry;
    }
    std::chrono::milliseconds get_interval(size_t /*retry_count*/) override {
        return _interval;
    }
private:
    std::chrono::milliseconds _interval;
};

class ConnectionFactory {
public:
    virtual ~ConnectionFactory() = default;
    virtual std::shared_ptr<Connection> create() = 0;
};

template<typename T>
class ConnectionGuard {
public:
    using Deleter = std::function<void(T*)>;
    ConnectionGuard(std::shared_ptr<T> conn, Deleter deleter)
        : _conn(std::move(conn)), _deleter(std::move(deleter)) {}
    ~ConnectionGuard() {
        if (_conn) {
            _deleter(_conn.get());
        }
    }
    ConnectionGuard(const ConnectionGuard&) = delete;
    ConnectionGuard& operator=(const ConnectionGuard&) = delete;
    
    ConnectionGuard(ConnectionGuard&& other) noexcept
    : _conn(std::move(other._conn))
    , _deleter(std::move(other._deleter))
    {
        other._conn.reset();
        other._deleter = nullptr;
    }

    ConnectionGuard& operator=(ConnectionGuard&& other) noexcept {
        if (this != &other) {
            if (_conn && _deleter) {
                _deleter(_conn.get());
            }

            _conn = std::move(other._conn);
            _deleter = std::move(other._deleter);

            other._conn.reset();
            other._deleter = nullptr;
        }
        return *this;
    }

    T* operator->() const { return _conn.get(); }
    T& operator*() const { return *_conn.get(); }
    explicit operator bool() const { return static_cast<bool>(_conn); }
private:
   std::shared_ptr<T> _conn;
   Deleter _deleter;
};

struct ConnectionPoolConfig {
    size_t min_approximate_pool_size = 5;
    size_t max_approximate_pool_size = 20;
    std::chrono::milliseconds borrow_timeout = std::chrono::seconds(3);
    std::chrono::milliseconds health_check_interval = std::chrono::seconds(30);
    size_t create_retry_count = 3;
    std::chrono::milliseconds retry_interval = std::chrono::milliseconds(500);
    std::chrono::milliseconds idle_timeout = std::chrono::minutes(5);
};

struct ConnectionPoolMetrics {
    std::atomic<size_t> borrow_count{0};
    std::atomic<size_t> return_count{0};
    std::atomic<size_t> timeout_count{0};
    std::atomic<size_t> create_fail_count{0};
    std::atomic<size_t> invalid_count{0};
    std::atomic<size_t> idle_recycle_count{0};
    std::atomic<size_t> abandoned_count{0};
};

template<typename T>
class ConnectionPool{
    static_assert(std::is_base_of<Connection,T>::value, 
                  "T must inherit from Connection");
public:
    using Config = ConnectionPoolConfig;
    using Metrics = ConnectionPoolMetrics;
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
        init_min_connections();
        _health_check_thread = std::thread(&ConnectionPool::health_check_loop, this);
    }
    ~ConnectionPool(){
        shutdown(true);
        if(_health_check_thread.joinable()){
            _health_check_thread.join();
        }
    }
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
    ConnectionGuard<T> borrow() {
        return borrow(_config.borrow_timeout);
    }
    ConnectionGuard<T> borrow(std::chrono::milliseconds timeout){
        auto conn = borrow_raw(timeout);
        return ConnectionGuard<T>(conn, [this](T* ptr){
            if(ptr) this->unborrow(ptr->shared_from_this());
        });
    }
    struct Stats {
        size_t idle_count;
        size_t borrowed_count;
        size_t total_count;
    };
    Stats get_stats() {
        std::lock_guard<std::mutex> lk(_mutex);
        return { _pool.size(), _borrowed.size(), _pool.size() + _borrowed.size() };
    }
    const Metrics& get_metrics() const noexcept { return _metrics; }
private:
    void init_min_connections(){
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

    std::shared_ptr<T> borrow_raw(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(_mutex);
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        while (true) {
            if (_shutdown) {
                throw ConnectionUnavailable();
            }

            if (!_pool.empty()) {
                auto conn_base = _pool.front();
                _pool.pop_front();

                auto conn = std::static_pointer_cast<T>(conn_base);
                if (_health_check->check(conn)) {
                    _borrowed.insert(conn_base);
                    _metrics.borrow_count++;
                    return conn;
                }

                _metrics.invalid_count++;
                lk.unlock();
                add_connection(1);
                lk.lock();
                continue;
            }

            const size_t total = _pool.size() + _borrowed.size();
            if (total < _config.max_approximate_pool_size) {
                lk.unlock();
                add_connection(1);
                lk.lock();
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                _metrics.timeout_count++;
                throw ConnectionTimeout(timeout);
            }

            if (_cond.wait_until(lk, deadline) == std::cv_status::timeout) {
                _metrics.timeout_count++;
                throw ConnectionTimeout(timeout);
            }
        }
    }

    void unborrow(const std::shared_ptr<Connection>& conn_base) {
        std::unique_lock<std::mutex> lk(_mutex);
        if (_shutdown) return;

        auto it = _borrowed.find(conn_base);
        if (it == _borrowed.end()) {
            return;
        }
        _borrowed.erase(it);

        if (!_health_check->check(conn_base)) {
            _metrics.invalid_count++;
            lk.unlock();
            add_connection(1);
            return;
        }
        
        conn_base->update_last_used();
        _pool.push_back(conn_base);
        _metrics.return_count++;
        _cond.notify_one();
    }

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

    void add_connection(int nums) {
        std::deque<std::shared_ptr<Connection>> tmpDeque;
        try {
            for(int i=0;i<nums;++i){
                tmpDeque.push_back(create_connection());
            }

            std::lock_guard<std::mutex> lk(_mutex);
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
            std::lock_guard<std::mutex> lk(_mutex);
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

    int recycle_abandoned(){
        int abandoned_nums=0;
        for (auto it = _borrowed.begin(); it != _borrowed.end(); ) {
            if (it->unique()) {
                it = _borrowed.erase(it);
                abandoned_nums++;
            } else {
                ++it;
            }
        }
        _metrics.abandoned_count+=abandoned_nums;
        return abandoned_nums;
    }

    void health_check_loop(){
        while(!_shutdown.load()){
            std::unique_lock<std::mutex> lk(_mutex);
            if(_shutdown.load()) break;
            size_t needAddSumConn=0;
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
            needAddSumConn=std::max(needAddSumConn,_config.min_approximate_pool_size-_pool.size());
            needAddSumConn=std::min(needAddSumConn,_config.max_approximate_pool_size-_pool.size());
            lk.unlock();
            add_connection(needAddSumConn);

            std::this_thread::sleep_for(_config.health_check_interval);
        }
    }
    Config                                          _config;
    std::shared_ptr<ConnectionFactory>              _factory;
    std::shared_ptr<HealthCheckStrategy>            _health_check;
    std::shared_ptr<RetryStrategy>                  _retry_strategy;
    std::deque<std::shared_ptr<Connection>>         _pool;
    std::unordered_set<std::shared_ptr<Connection>> _borrowed;
    std::mutex                                      _mutex;
    std::condition_variable                         _cond;
    std::thread                                     _health_check_thread;
    std::atomic<bool>                               _shutdown;
    Metrics                                         _metrics;
};

}

#endif