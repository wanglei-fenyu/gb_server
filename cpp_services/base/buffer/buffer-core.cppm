// ============================================================================
// gb.base.buffer : buffer — BufferHandle、TranBufPool、ReadBuffer / WriteBuffer
// ============================================================================
module;
#include <atomic>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <string>

export module gb.base.buffer : core;
import gb.base.define;
import gb.base.misc;
export {
namespace gb
{


//buffer块
struct BufferHandle
{
    char* data; //数据首地址
    int   size; //数据大小

    union
    {
        int capacity; //WriteBuffer 使用，块的容量
        int offset;   //ReadBuffer 使用，块的起始位置
    };

    BufferHandle(char* _data, int _capacity) :
        data(_data), size(0), capacity(_capacity) {}

    BufferHandle(char* _data, int _size, int _offset) :
        data(_data), size(_size), offset(_offset) {}
};


} // namespace gb

namespace gb
{
// 基础块大小 = 64B；最大膨胀因子：64<<9 = 32K
inline constexpr unsigned kTranBufBlockBaseSize  = 64u;
inline constexpr unsigned kTranBufBlockMaxFactor = 9u;
} // namespace gb

/// <summary>
/// 线程安全的传输缓冲区内存池
/// 支持引用计数用于写时复制语义
/// int和atomic<int>大小相同
/// 块布局：BlockSize(int*1) + RefCount(atomic<int>) + Data
/// </summary>


namespace gb
{


class TranBufPool
{
public:
    inline static void* malloc(int factor = 0)
    {
        void* p = ::malloc(kTranBufBlockBaseSize << factor);
        if (p != nullptr)
        {
            *(reinterpret_cast<int*>(p)) = kTranBufBlockBaseSize << factor; // 在开头存储块大小
            //*(reinterpret_cast<int*>(p) + 1) = 1;                                      // 初始化引用计数为1
            auto refCount = reinterpret_cast<std::atomic<int>*>(p) + 1;
            *refCount     = 1;
            p             = reinterpret_cast<int*>(p) + 2; // 跳过两个int大小的字段，返回数据指针
        }
        return p;
    }


    inline static int block_size(void* p)
    {
        return *(reinterpret_cast<int*>(p) - 2);
    }

    inline static int capacity(void* p)
    {
        // 块开头的总大小 - 两个int大小的元数据字段
        return *(reinterpret_cast<int*>(p) - 2) - sizeof(int) * 2;
    }

    inline static void add_ref(void* p)
    {
        auto refCount = reinterpret_cast<std::atomic<int>*>(p) - 1;
        //refCount->fetch_add(1, std::memory_order_relaxed);
        atomic_inc(refCount);
    }

    inline static void free(void* p)
    {
        auto refCount = reinterpret_cast<std::atomic<int>*>(p) - 1;
        if (atomic_dec_ret_old(refCount) == 1)
        {
            ::free(reinterpret_cast<int*>(p) - 2);
        }
        //if (atomic_dec_ret_old(reinterpret_cast<int*>(p) - 1) == 1)
        //{
        //    ::free(reinterpret_cast<int*>(p) - 2);
        //}
    }
};

} // namespace gb

namespace gb
{


using BufferHandlePtr              = std::shared_ptr<BufferHandle>;
using BufHandleList                = std::deque<BufferHandle>;
using BufHandleListIterator        = std::deque<BufferHandle>::iterator;
using BufHandleListReverseIterator = std::deque<BufferHandle>::reverse_iterator;

class ReadBuffer : public google::protobuf::io::ZeroCopyInputStream
{
public:
    ReadBuffer();
    virtual ~ReadBuffer();

    /**
     * 向buffer中添加bufferHandle
     * 前提条件：
     *      1.之前没有调用过Next()、Backup()或Skip()方法
     *      2.buf_handle的大小应该大于0
     *      3.read_buffer不应该为NULL
     */
    void Append(const BufferHandle& buf_handle);
    void Append(const ReadBuffer* read_buffer);

    //获取缓冲区总的字节数
    int64_t TotalCount() const;

    //获取缓冲区占用块的个数
    int BlockCount() const;

    //获取缓冲区占用的总块大小。
    int64_t TotalBlockSize() const;

    std::string ToString();

    bool    Next(const void** data, int* size);
    void    BackUp(int count);
    bool    Skip(int count);
    int64_t ByteCount() const;

private:
    BufHandleList         _buf_list;
    int64_t               _total_block_size; //缓冲区总的块大小
    int64_t               _total_bytes;      //缓冲区总字节
    BufHandleListIterator _cur_it;           //当前节点
    int                   _cur_pos;
    int                   _last_bytes; //最后读取的字节数
    int64_t               _read_bytes; //总共读取的字节数

    ReadBuffer(const ReadBuffer&) = delete;
    ReadBuffer& operator=(const ReadBuffer&) = delete;
};


class WriteBuffer : public google::protobuf::io::ZeroCopyOutputStream
{
public:
    WriteBuffer();
    virtual ~WriteBuffer();


    int64_t TotalCapacity() const;

    int BlockCount() const;

    int64_t TotalBlockSize() const;


    /**
     * 从Writebuffer(输出流)取出数据，将其写入到ReadBuffer(输入流)
     * 执行完之后 WriteBuffer会被清空  就像一个全新的WriteBuffer
     */
    void SwapOut(ReadBuffer* is);

    /**
     * 在缓冲区中保留一些空间。
     * 成功，返回预留空间的头部位置。
     * 失败，返回-1。
     */
    int64_t Reserve(int count);

    void SetData(int64_t pos, const char* data, int size);

    bool    Next(void** data, int* size);
    void    BackUp(int count);
    int64_t ByteCount() const;

    bool Append(const std::string& data);
    bool Append(const char* data, int size);


    void set_base_block_factor(size_t factor);

    size_t base_block_factor();

private:
    // 在这个buffer结尾拓展一个新的内存块
    bool Extend();

private:
    BufHandleList _buf_list;
    int64_t       _total_block_size;  //缓冲区中的总块大小
    int64_t       _total_capacity;    //缓冲区中的总容量
    int           _last_bytes;        //最后写入的字节数
    int64_t       _write_bytes;       //总共写入的字节数
    size_t        _base_block_factor; //内存块膨胀因子

    WriteBuffer(const WriteBuffer&) = delete;
    WriteBuffer& operator=(const WriteBuffer&) = delete;
};

using ReadBufferPtr = std::shared_ptr<ReadBuffer>;
using WriteBufferPtr = std::shared_ptr<WriteBuffer>;

} // namespace gb
} // export
