# C++ Connection Pool - 通用连接池实现

C++通用连接池库，用于管理各类持久连接资源（如数据库连接、网络连接等）。提供 **带注释版**（`connection_pool.hpp`）和 **无注释精简版**（`connection_pool_pure.hpp`），满足“学习研究”和“生产部署”等不同场景的使用需求。


## 功能特性

- **🔒 线程安全**：基于互斥锁和条件变量实现，支持高并发场景下的连接借还。
- **🧹 自动资源管理**：通过`ConnectionGuard`的RAII机制，确保连接自动归还，避免资源泄露。
- **⚙️ 灵活配置**：可自定义池大小、借超时、健康检查间隔、重试策略等。
- **🔍 健康检查**：支持自定义健康检查策略，自动剔除无效连接和空闲超时连接。
- **🔄 自动重试**：连接创建失败时自动重试，重试策略可自定义。
- **📊 完善监控**：内置多种指标（借出数、归还数、超时数、无效数等），便于问题排查。
- **🚿 泄露防护**：自动回收被丢弃的连接，保证池资源可控。
- **🛠️ 优雅关闭**：支持等待所有借出连接归还后再关闭，保证业务逻辑完整性。


## 头文件说明

- `src/connection_pool.hpp`：**带注释版本**，包含完整的代码说明、设计思路和注意事项，适合学习、调试和二次开发。
- `src/connection_pool_pure.hpp`：**无注释精简版本**，仅保留核心代码逻辑，适合生产环境部署（减少编译开销、降低维护复杂度）。


## 使用方法

### 步骤1：定义自定义连接类
继承`xianyu::Connection`，实现`is_valid`方法以判断连接有效性（两个头文件接口完全一致）。

```cpp
#include "src/connection_pool.hpp" // 或包含 connection_pool_pure.hpp
class MyConnection : public xianyu::Connection {
public:
    bool is_valid() override {
        // 实现连接有效性检查逻辑（如数据库连接存活检测、socket状态检测等）
        return _isValid;
    }
    void invalidate() { _isValid = false; } // 用于模拟连接失效
private:
    bool _isValid = true;
};
```

### 步骤2：实现连接工厂
继承`xianyu::ConnectionFactory`，实现`create`方法以创建具体连接。

```cpp
class MyConnectionFactory : public xianyu::ConnectionFactory {
public:
    std::shared_ptr<xianyu::Connection> create() override {
        // 实现连接创建逻辑（如初始化数据库连接、建立socket等）
        return std::make_shared<MyConnection>();
    }
};
```

### 步骤3：配置并使用连接池

```cpp
#include "src/connection_pool.hpp" // 或包含 connection_pool_pure.hpp

int main() {
    // 配置连接池参数
    xianyu::ConnectionPoolConfig config;
    config.min_approximate_pool_size = 5;    // 最小池大小
    config.max_approximate_pool_size = 20;   // 最大池大小
    config.borrow_timeout = std::chrono::seconds(3); // 借连接超时时间

    // 创建连接工厂和连接池
    auto factory = std::make_shared<MyConnectionFactory>();
    xianyu::ConnectionPool<MyConnection> pool(config, factory);

    // 借出连接（RAII自动归还）
    {
        auto connGuard = pool.borrow();
        if (connGuard) {
            MyConnection& conn = *connGuard;
            // 执行业务操作（如执行SQL、发送网络请求等）
        }
    } // 离开作用域，连接自动归还到池

    return 0;
}
```


## 编译与测试

### 编译
项目使用CMake构建，执行以下命令：

```bash
mkdir build && cd build
cmake ..
make
```

### 测试
测试基于Google Test框架，编译后可运行测试程序：

```bash
cd build/test
./test_connection_pool
```


## 项目结构

```
.
├── .vscode/                  # VSCode配置目录
├── build/                    # 编译输出目录
├── src/                      # 源代码目录
│   ├── connection_pool_pure.hpp  # 无注释精简版头文件
│   └── connection_pool.hpp       # 带注释版头文件
├── test/                     # 单元测试目录
│   ├── CMakeLists.txt        # 测试模块构建配置
│   └── test_connection_pool.cpp  # 单元测试代码
├── CMakeLists.txt            # 项目根构建配置文件
└── README.md                 # 项目说明文档
```