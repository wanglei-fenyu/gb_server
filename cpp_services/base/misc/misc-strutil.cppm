// ============================================================================
// gb.base.misc : strutil — 字符串/数值解析与格式化工具
// ============================================================================
module;
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

export module gb.base.misc : strutil;
export {
namespace strutil {

    /// 去除首尾空白（空格/制表符/换行）。
    inline std::string_view trim_view(std::string_view s) {
        auto is_space = [](char c) {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
        };
        while (!s.empty() && is_space(s.front()))
            s.remove_prefix(1);
        while (!s.empty() && is_space(s.back()))
            s.remove_suffix(1);
        return s;
    }

    /// 严格解析端口号：仅接受十进制数字，范围 1..65535。
    /// 失败（含空串、非数字、尾部杂字符、越界）返回 false 且不修改 out。
    inline bool parse_port(std::string_view s, uint16_t& out) {
        s = trim_view(s);
        if (s.empty())
            return false;
        // from_chars 不接受前导 '+'，也不接受空白，正好符合严格校验
        uint32_t value = 0;
        const char* begin = s.data();
        const char* end   = begin + s.size();
        auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc() || ptr != end)
            return false;
        if (value == 0 || value > 65535)
            return false;
        out = static_cast<uint16_t>(value);
        return true;
    }

    /// 严格解析有符号整数（可选前导 -），要求整串匹配。
    inline bool parse_int(std::string_view s, int& out) {
        s = trim_view(s);
        if (s.empty())
            return false;
        int value = 0;
        const char* begin = s.data();
        const char* end   = begin + s.size();
        auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc() || ptr != end)
            return false;
        out = value;
        return true;
    }

    //inline int stricmp( char const* c1, char const* c2 ) {
    //    return engine_stricmp( c1, c2 );
    //}

    inline std::string format( const char * _format, ... ) {
        va_list args1;
        va_start( args1, _format );

        va_list args2;
        va_copy( args2, args1 );

        // 先测量所需长度；注意结果可能短于 SSO capacity，
        // 必须按实际长度 resize 后再写入，否则返回的 string size 为 0
        const int num_of_chars = std::vsnprintf( nullptr, 0, _format, args1 );
        va_end( args1 );

        if ( num_of_chars <= 0 ) {
            va_end( args2 );
            return {};
        }

        std::string str( static_cast<size_t>( num_of_chars ) + 1, '\0' );
        std::vsnprintf( str.data( ), str.size( ), _format, args2 );
        va_end( args2 );

        str.resize( static_cast<size_t>( num_of_chars ) );
        return str;
    }

    inline std::string trim( const std::string &s ) {
        std::string::const_iterator it = s.begin( );
        while ( it != s.end( ) && isspace( *it ) )
            ++it;

        std::string::const_reverse_iterator rit = s.rbegin( );
        while ( rit.base( ) != it && isspace( *rit ) )
            ++rit;

        return std::string( it, rit.base( ) );
    }

    // 字符串替换
    inline int replace( std::string& str, const std::string& pattern, const std::string& newpat ) {
        int count = 0;
        const size_t nsize = newpat.size( );
        const size_t psize = pattern.size( );

        for ( size_t pos = str.find( pattern, 0 );
            pos != std::string::npos;
            pos = str.find( pattern, pos + nsize ) ) {
            str.replace( pos, psize, newpat );
            count++;
        }

        return count;
    }

    template<typename T>
    inline void split( const std::basic_string<T>& s, T c, std::vector< std::basic_string<T> > &v ) {
        if ( s.size( ) == 0 )
            return;

        typename std::basic_string< T >::size_type i = 0;
        typename std::basic_string< T >::size_type j = s.find( c );

        while ( j != std::basic_string<T>::npos ) {
            std::basic_string<T> buf = s.substr( i, j - i );

            if ( buf.size( ) > 0 )
                v.push_back( buf );

            i = ++j; j = s.find( c, j );
        }

        if ( j == std::basic_string<T>::npos ) {
            std::basic_string<T> buf = s.substr( i, s.length( ) - i );
            if ( buf.size( ) > 0 )
                v.push_back( buf );
        }
    }
}
} // export
