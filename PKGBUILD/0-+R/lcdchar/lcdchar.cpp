// rAudio character LCD / OLED daemon (C++17, zero external dependencies)
//
// Supports:
//   - I2C Backpacks: PCF8574 / PCF8574A, MCP23008, MCP23017 (Bank A & B)
//   - Native I2C:    AiP31068L, ST7032i, US2066 / SSD1311 (0x3C / 0x3D)
//   - RGB Backlight: PCA9633 (0x60 / 0x62), SGM31323 (0x30), SN3193 (0x6B)
//   - Direct GPIO:   4-bit HD44780 & WS0010 / RS0010 (Linux GPIO v2 ioctl, Pi 3/4/5)
//   - Char OLEDs:    WS0010 / RS0010 (parallel/backpack) & US2066 (native I2C)
//
// Compile:
//   g++ -O2 -std=c++17 -Wall -Wextra -s -o lcdchar lcdchar.cpp

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/gpio.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <variant>
#include <vector>

namespace fs = std::filesystem;
using Clock  = std::chrono::steady_clock;
using Ms     = std::chrono::milliseconds;

static constexpr const char* FILE_CONF   = "/srv/http/data/system/lcdchar.json";
static constexpr const char* FILE_STATUS = "/srv/http/data/shm/status.json";
static constexpr const char* FIFO_PATH   = "/tmp/lcdchar.fifo";
static constexpr int BACKLIGHT_OFF_DELAY = 60; // seconds

static volatile sig_atomic_t g_running = 1;
static void onSignal( int ) { g_running = 0; }

static std::string toUpper( std::string s ) {
    for ( char& c : s ) c = static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
    return s;
}

static std::string trim( const std::string& s ) {
    size_t a = s.find_first_not_of( " \t\r\n" );
    if ( a == std::string::npos ) return "";
    size_t b = s.find_last_not_of( " \t\r\n" );
    return s.substr( a, b - a + 1 );
}

// ---------------------------------------------------------------------------
// Minimal RFC-8259 JSON parser
// ---------------------------------------------------------------------------
struct JsonVal {
    using Obj = std::unordered_map<std::string, JsonVal>;
    using Arr = std::vector<JsonVal>;
    std::variant<std::monostate, bool, double, std::string, Arr, Obj> v;

    bool isNull() const { return std::holds_alternative<std::monostate>( v ); }
    bool isBool() const { return std::holds_alternative<bool>( v ); }

    const JsonVal& get( const std::string& k ) const {
        static const JsonVal empty{};
        if ( auto* o = std::get_if<Obj>( &v ) ) {
            auto it = o->find( k );
            if ( it != o->end() ) return it->second;
        }
        return empty;
    }
    bool has( const std::string& k ) const {
        if ( auto* o = std::get_if<Obj>( &v ) ) return o->find( k ) != o->end();
        return false;
    }
    const Arr* asArr() const { return std::get_if<Arr>( &v ); }
    std::string asStr() const {
        if ( auto* s = std::get_if<std::string>( &v ) ) return *s;
        if ( auto* d = std::get_if<double>( &v ) ) {
            int64_t iv = std::llround( *d );
            if ( std::fabs( *d - static_cast<double>( iv ) ) < 1e-9 ) return std::to_string( iv );
            std::array<char, 32> buf{};
            std::snprintf( buf.data(), buf.size(), "%g", *d );
            return buf.data();
        }
        return "";
    }
    bool asFlag() const {
        if ( auto* b = std::get_if<bool>( &v ) ) return *b;
        if ( auto* d = std::get_if<double>( &v ) ) return std::llround( *d ) == 1;
        if ( auto* s = std::get_if<std::string>( &v ) )
            return *s == "true" || *s == "TRUE" || *s == "True" || *s == "1";
        return false;
    }
    int64_t asNum() const {
        if ( auto* d = std::get_if<double>( &v ) ) return std::llround( *d );
        if ( auto* s = std::get_if<std::string>( &v ) ) {
            try { return std::llround( std::stod( *s ) ); } catch ( ... ) {}
        }
        return 0;
    }
};

class JsonParser {
    const std::string& s_;
    size_t i_ = 0;

    void ws() { while ( i_ < s_.size() && static_cast<unsigned char>( s_.at( i_ ) ) <= 0x20 ) ++i_; }
    static void appendUtf8( std::string& out, uint32_t cp ) {
        if ( cp <= 0x7F ) out.push_back( static_cast<char>( cp ) );
        else if ( cp <= 0x7FF ) {
            out.push_back( static_cast<char>( 0xC0 | ( cp >> 6 ) ) );
            out.push_back( static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
        } else if ( cp <= 0xFFFF ) {
            out.push_back( static_cast<char>( 0xE0 | ( cp >> 12 ) ) );
            out.push_back( static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) ) );
            out.push_back( static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
        } else {
            out.push_back( static_cast<char>( 0xF0 | ( cp >> 18 ) ) );
            out.push_back( static_cast<char>( 0x80 | ( ( cp >> 12 ) & 0x3F ) ) );
            out.push_back( static_cast<char>( 0x80 | ( ( cp >> 6 ) & 0x3F ) ) );
            out.push_back( static_cast<char>( 0x80 | ( cp & 0x3F ) ) );
        }
    }
    uint32_t hex4() {
        uint32_t v = 0;
        for ( int k = 0; k < 4 && i_ < s_.size(); ++k, ++i_ ) {
            char c = s_.at( i_ );
            v <<= 4;
            if ( c >= '0' && c <= '9' ) v |= ( c - '0' );
            else if ( c >= 'a' && c <= 'f' ) v |= ( c - 'a' + 10 );
            else if ( c >= 'A' && c <= 'F' ) v |= ( c - 'A' + 10 );
        }
        return v;
    }
    std::string parseStr() {
        std::string out;
        ++i_;
        while ( i_ < s_.size() ) {
            char c = s_.at( i_++ );
            if ( c == '"' ) return out;
            if ( c == '\\' && i_ < s_.size() ) {
                char e = s_.at( i_++ );
                switch ( e ) {
                    case '"': case '\\': case '/': out.push_back( e ); break;
                    case 'b': out.push_back( '\b' ); break;
                    case 'f': out.push_back( '\f' ); break;
                    case 'n': out.push_back( '\n' ); break;
                    case 'r': out.push_back( '\r' ); break;
                    case 't': out.push_back( '\t' ); break;
                    case 'u': {
                        uint32_t cp = hex4();
                        if ( cp >= 0xD800 && cp <= 0xDBFF && i_ + 1 < s_.size() && s_.at( i_ ) == '\\' && s_.at( i_ + 1 ) == 'u' ) {
                            i_ += 2;
                            uint32_t lo = hex4();
                            cp = 0x10000 + ( ( cp - 0xD800 ) << 10 ) + ( lo - 0xDC00 );
                        }
                        appendUtf8( out, cp );
                        break;
                    }
                    default: out.push_back( e ); break;
                }
            } else {
                out.push_back( c );
            }
        }
        return out;
    }
public:
    explicit JsonParser( const std::string& s ) : s_( s ) {}
    std::optional<JsonVal> parse() {
        ws();
        if ( i_ >= s_.size() ) return std::nullopt;
        char c = s_.at( i_ );
        if ( c == '"' ) return JsonVal{ parseStr() };
        if ( c == '{' ) {
            ++i_;
            JsonVal::Obj obj;
            ws();
            if ( i_ < s_.size() && s_.at( i_ ) == '}' ) { ++i_; return JsonVal{ std::move( obj ) }; }
            while ( i_ < s_.size() ) {
                ws();
                if ( i_ >= s_.size() || s_.at( i_ ) != '"' ) return std::nullopt;
                std::string key = parseStr();
                ws();
                if ( i_ >= s_.size() || s_.at( i_ ) != ':' ) return std::nullopt;
                ++i_;
                auto val = parse();
                if ( !val ) return std::nullopt;
                obj[ std::move( key ) ] = std::move( *val );
                ws();
                if ( i_ < s_.size() && s_.at( i_ ) == ',' ) { ++i_; continue; }
                if ( i_ < s_.size() && s_.at( i_ ) == '}' ) { ++i_; return JsonVal{ std::move( obj ) }; }
                return std::nullopt;
            }
            return std::nullopt;
        }
        if ( c == '[' ) {
            ++i_;
            JsonVal::Arr arr;
            ws();
            if ( i_ < s_.size() && s_.at( i_ ) == ']' ) { ++i_; return JsonVal{ std::move( arr ) }; }
            while ( i_ < s_.size() ) {
                auto val = parse();
                if ( !val ) return std::nullopt;
                arr.push_back( std::move( *val ) );
                ws();
                if ( i_ < s_.size() && s_.at( i_ ) == ',' ) { ++i_; continue; }
                if ( i_ < s_.size() && s_.at( i_ ) == ']' ) { ++i_; return JsonVal{ std::move( arr ) }; }
                return std::nullopt;
            }
            return std::nullopt;
        }
        if ( s_.compare( i_, 4, "true" ) == 0 )  { i_ += 4; return JsonVal{ true }; }
        if ( s_.compare( i_, 5, "false" ) == 0 ) { i_ += 5; return JsonVal{ false }; }
        if ( s_.compare( i_, 4, "null" ) == 0 )  { i_ += 4; return JsonVal{}; }
        char* end = nullptr;
        double d  = std::strtod( s_.c_str() + i_, &end );
        if ( end && end != s_.c_str() + i_ ) {
            i_ = static_cast<size_t>( end - s_.c_str() );
            return JsonVal{ d };
        }
        return std::nullopt;
    }
};

static std::optional<JsonVal> loadJsonFile( const char* path ) {
    std::ifstream f( path );
    if ( !f ) return std::nullopt;
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string content = ss.str();
    if ( content.empty() ) return std::nullopt;
    return JsonParser( content ).parse();
}

// ---------------------------------------------------------------------------
// RGB Color Parser (#RRGGBB, #RGB, 0xRRGGBB, "R G B", "R,G,B", or preset name)
// ---------------------------------------------------------------------------
static bool parseColor( const std::string& raw, std::array<uint8_t, 3>& out ) {
    std::string s = trim( raw );
    if ( s.empty() ) return false;

    std::string u = toUpper( s );
    if ( u == "WHITE" )   { out = { 255, 255, 255 }; return true; }
    if ( u == "WARM" )    { out = { 255, 190, 110 }; return true; }
    if ( u == "AMBER" )   { out = { 255, 140,   0 }; return true; }
    if ( u == "ORANGE" )  { out = { 255,  80,   0 }; return true; }
    if ( u == "RED" )     { out = { 255,   0,   0 }; return true; }
    if ( u == "GREEN" )   { out = {   0, 255,   0 }; return true; }
    if ( u == "BLUE" )    { out = {   0,   0, 255 }; return true; }
    if ( u == "CYAN" )    { out = {   0, 255, 255 }; return true; }
    if ( u == "ICE" )     { out = { 140, 220, 255 }; return true; }
    if ( u == "MAGENTA" ) { out = { 255,   0, 255 }; return true; }
    if ( u == "PURPLE" )  { out = { 140,   0, 255 }; return true; }
    if ( u == "YELLOW" )  { out = { 255, 220,   0 }; return true; }

    auto isHex = []( const std::string& h ) {
        return !h.empty() && std::all_of( h.begin(), h.end(), []( unsigned char c ) { return std::isxdigit( c ); } );
    };

    std::string hex;
    if ( s.front() == '#' ) hex = s.substr( 1 );
    else if ( s.size() == 8 && ( s.rfind( "0x", 0 ) == 0 || s.rfind( "0X", 0 ) == 0 ) ) hex = s.substr( 2 );
    else if ( s.size() == 6 && isHex( s ) ) hex = s;

    if ( hex.size() == 3 && isHex( hex ) ) {
        char c0 = hex.at( 0 ), c1 = hex.at( 1 ), c2 = hex.at( 2 );
        hex = std::string{ c0, c0, c1, c1, c2, c2 };
    }

    if ( hex.size() == 6 && isHex( hex ) ) {
        uint32_t v = static_cast<uint32_t>( std::strtoul( hex.c_str(), nullptr, 16 ) );
        out = {
            static_cast<uint8_t>( ( v >> 16 ) & 0xFF ),
            static_cast<uint8_t>( ( v >>  8 ) & 0xFF ),
            static_cast<uint8_t>(   v         & 0xFF )
        };
        return true;
    }

    for ( char& c : s ) if ( c == ',' ) c = ' ';
    std::istringstream iss( s );
    int r = 0, g = 0, b = 0;
    if ( iss >> r >> g >> b ) {
        out = {
            static_cast<uint8_t>( std::clamp( r, 0, 255 ) ),
            static_cast<uint8_t>( std::clamp( g, 0, 255 ) ),
            static_cast<uint8_t>( std::clamp( b, 0, 255 ) )
        };
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Low-level I2C Helpers & Safe Multi-Bus Auto-Detection
// ---------------------------------------------------------------------------
static bool i2cWriteBytes( int bus_fd, int addr, const uint8_t* data, size_t len ) {
    if ( ::ioctl( bus_fd, I2C_SLAVE, addr ) < 0 ) return false;
    return ::write( bus_fd, data, len ) == static_cast<ssize_t>( len );
}

static bool i2cReadByte( int bus_fd, int addr, uint8_t& out ) {
    if ( ::ioctl( bus_fd, I2C_SLAVE, addr ) < 0 ) return false;
    return ::read( bus_fd, &out, 1 ) == 1;
}

static bool i2cWriteReg( int bus_fd, int addr, uint8_t reg, uint8_t val ) {
    std::array<uint8_t, 2> buf = { reg, val };
    return i2cWriteBytes( bus_fd, addr, buf.data(), buf.size() );
}

static bool i2cReadReg( int bus_fd, int addr, uint8_t reg, uint8_t& val ) {
    std::array<i2c_msg, 2> msgs{};
    msgs.at( 0 ).addr  = static_cast<uint16_t>( addr );
    msgs.at( 0 ).flags = 0;
    msgs.at( 0 ).len   = 1;
    msgs.at( 0 ).buf   = &reg;

    msgs.at( 1 ).addr  = static_cast<uint16_t>( addr );
    msgs.at( 1 ).flags = I2C_M_RD;
    msgs.at( 1 ).len   = 1;
    msgs.at( 1 ).buf   = &val;

    i2c_rdwr_ioctl_data rdwr{};
    rdwr.msgs  = msgs.data();
    rdwr.nmsgs = static_cast<uint32_t>( msgs.size() );
    if ( ::ioctl( bus_fd, I2C_RDWR, &rdwr ) >= 0 ) return true;

    if ( !i2cWriteBytes( bus_fd, addr, &reg, 1 ) ) return false;
    return i2cReadByte( bus_fd, addr, val );
}

static std::string probeExpanderChip( int bus_fd, int addr ) {
    if ( addr >= 0x38 ) return "PCF8574";

    uint8_t initial = 0x08;
    (void)i2cReadByte( bus_fd, addr, initial );

    uint8_t orig02 = 0, v1 = 0, v2 = 0;
    (void)i2cReadReg( bus_fd, addr, 0x02, orig02 );

    bool ok1 = i2cWriteReg( bus_fd, addr, 0x02, 0x50 ) && i2cReadReg( bus_fd, addr, 0x02, v1 );
    bool ok2 = i2cWriteReg( bus_fd, addr, 0x02, 0xA2 ) && i2cReadReg( bus_fd, addr, 0x02, v2 );

    if ( ok1 && ok2 && v1 == 0x50 && v2 == 0xA2 ) {
        (void)i2cWriteReg( bus_fd, addr, 0x02, orig02 );
        uint8_t orig0D = 0, v3 = 0;
        (void)i2cReadReg( bus_fd, addr, 0x0D, orig0D );
        bool is17 = i2cWriteReg( bus_fd, addr, 0x0D, 0x5A )
                 && i2cReadReg( bus_fd, addr, 0x0D, v3 )
                 && ( v3 == 0x5A );
        (void)i2cWriteReg( bus_fd, addr, 0x0D, orig0D );
        return is17 ? "MCP23017" : "MCP23008";
    }

    uint8_t restore = static_cast<uint8_t>( initial & ~0x04 );
    (void)i2cWriteBytes( bus_fd, addr, &restore, 1 );
    return "PCF8574";
}

struct DetectedI2c {
    int         port    = 1;
    int         addr    = 0;
    std::string chip;
    int         bl_addr = 0;
    std::string bl_chip;
};

static void detectCompanionBacklight( int bus_fd, DetectedI2c& det ) {
    uint8_t dummy = 0;
    if ( i2cReadByte( bus_fd, 0x30, dummy ) ) {
        det.bl_addr = 0x30; det.bl_chip = "SGM31323";
    } else if ( i2cReadByte( bus_fd, 0x60, dummy ) ) {
        det.bl_addr = 0x60; det.bl_chip = "PCA9633";
    } else if ( i2cReadByte( bus_fd, 0x62, dummy ) ) {
        det.bl_addr = 0x62; det.bl_chip = "PCA9633";
    } else {
        const std::array<uint8_t, 2> sn_nop = { 0x07, 0x00 };
        if ( i2cWriteBytes( bus_fd, 0x6B, sn_nop.data(), sn_nop.size() ) ) {
            det.bl_addr = 0x6B; det.bl_chip = "SN3193";
        }
    }
}

static bool isDisplayDdcBus( int port ) {
    std::ifstream f( "/sys/class/i2c-dev/i2c-" + std::to_string( port ) + "/name" );
    if ( !f ) return false;
    std::string name;
    std::getline( f, name );
    std::string u = toUpper( name );
    for ( const char* skip : { "BROADCOM STB", "HDMI", "DDC", "I915", "AMDGPU", "RADEON", "NOUVEAU", "NVIDIA", "DP-" } ) {
        if ( u.find( skip ) != std::string::npos ) return true;
    }
    return false;
}

static std::vector<int> listI2cPorts() {
    std::vector<int> ports;
    std::error_code ec;
    for ( const auto& entry : fs::directory_iterator( "/dev", ec ) ) {
        std::string name = entry.path().filename().string();
        if ( name.rfind( "i2c-", 0 ) != 0 ) continue;
        char* end = nullptr;
        long p = std::strtol( name.c_str() + 4, &end, 10 );
        if ( end && *end == '\0' && p >= 0 && p < 256 && !isDisplayDdcBus( static_cast<int>( p ) ) )
            ports.push_back( static_cast<int>( p ) );
    }
    std::sort( ports.begin(), ports.end(), []( int a, int b ) {
        if ( a == 1 || b == 1 ) return a == 1;
        return a < b;
    } );
    return ports;
}

static void scanPortLcds( int port, std::vector<DetectedI2c>& out ) {
    std::string dev = "/dev/i2c-" + std::to_string( port );
    int fd = ::open( dev.c_str(), O_RDWR | O_CLOEXEC );
    if ( fd < 0 ) return;

    uint8_t dummy = 0;
    const std::array<uint8_t, 2> nop = { 0x00, 0x00 };

    for ( int a : { 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27 } ) {
        if ( i2cReadByte( fd, a, dummy ) )
            out.push_back( { port, a, probeExpanderChip( fd, a ), 0, "" } );
    }
    for ( int a : { 0x38, 0x39, 0x3A, 0x3B, 0x3F } ) {
        if ( i2cReadByte( fd, a, dummy ) )
            out.push_back( { port, a, "PCF8574", 0, "" } );
    }
    if ( i2cWriteBytes( fd, 0x3E, nop.data(), nop.size() ) ) {
        DetectedI2c det{ port, 0x3E, "AiP31068", 0, "" };
        detectCompanionBacklight( fd, det );
        out.push_back( std::move( det ) );
    }
    for ( int a : { 0x3C, 0x3D } ) {
        if ( i2cWriteBytes( fd, a, nop.data(), nop.size() ) || i2cReadByte( fd, a, dummy ) )
            out.push_back( { port, a, "US2066", 0, "" } );
    }

    ::close( fd );
}

static std::optional<DetectedI2c> detectI2cLcd( int port, int fixed_addr = 0, bool prefer_us2066 = false ) {
    std::string dev = "/dev/i2c-" + std::to_string( port );
    int fd = ::open( dev.c_str(), O_RDWR | O_CLOEXEC );
    if ( fd < 0 ) return std::nullopt;

    DetectedI2c det;
    det.port = port;
    uint8_t dummy = 0;
    const std::array<uint8_t, 2> nop = { 0x00, 0x00 };

    if ( fixed_addr > 0 ) {
        det.addr = fixed_addr;
        if ( fixed_addr == 0x3E ) {
            if ( !i2cWriteBytes( fd, 0x3E, nop.data(), nop.size() ) && !i2cReadByte( fd, 0x3E, dummy ) ) {
                ::close( fd ); return std::nullopt;
            }
            det.chip = "AiP31068";
            detectCompanionBacklight( fd, det );
        } else if ( fixed_addr == 0x3C || fixed_addr == 0x3D ) {
            if ( !i2cWriteBytes( fd, fixed_addr, nop.data(), nop.size() ) && !i2cReadByte( fd, fixed_addr, dummy ) ) {
                ::close( fd ); return std::nullopt;
            }
            det.chip = "US2066";
        } else {
            uint8_t safe_bl = 0x08;
            if ( !i2cReadByte( fd, fixed_addr, dummy ) && !i2cWriteBytes( fd, fixed_addr, &safe_bl, 1 ) ) {
                ::close( fd ); return std::nullopt;
            }
            det.chip = probeExpanderChip( fd, fixed_addr );
        }
        ::close( fd );
        return det;
    }

    if ( prefer_us2066 ) {
        for ( int a : { 0x3C, 0x3D } ) {
            if ( i2cWriteBytes( fd, a, nop.data(), nop.size() ) || i2cReadByte( fd, a, dummy ) ) {
                det.addr = a;
                det.chip = "US2066";
                ::close( fd );
                return det;
            }
        }
        ::close( fd );
        return std::nullopt;
    }

    for ( int a : { 0x27, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26 } ) {
        if ( i2cReadByte( fd, a, dummy ) ) {
            det.addr = a;
            det.chip = probeExpanderChip( fd, a );
            ::close( fd );
            return det;
        }
    }
    for ( int a : { 0x3F, 0x38, 0x39, 0x3A, 0x3B } ) {
        if ( i2cReadByte( fd, a, dummy ) ) {
            det.addr = a;
            det.chip = "PCF8574";
            ::close( fd );
            return det;
        }
    }
    if ( i2cWriteBytes( fd, 0x3E, nop.data(), nop.size() ) ) {
        det.addr = 0x3E;
        det.chip = "AiP31068";
        detectCompanionBacklight( fd, det );
        ::close( fd );
        return det;
    }
    for ( int a : { 0x3C, 0x3D } ) {
        if ( i2cWriteBytes( fd, a, nop.data(), nop.size() ) || i2cReadByte( fd, a, dummy ) ) {
            det.addr = a;
            det.chip = "US2066";
            ::close( fd );
            return det;
        }
    }

    ::close( fd );
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// GPIO Helpers & Unified Display Driver
// ---------------------------------------------------------------------------
static int boardPinToBcm( int board ) {
    switch ( board ) {
        case  3: return  2; case  5: return  3; case  7: return  4; case  8: return 14;
        case 10: return 15; case 11: return 17; case 12: return 18; case 13: return 27;
        case 15: return 22; case 16: return 23; case 18: return 24; case 19: return 10;
        case 21: return  9; case 22: return 25; case 23: return 11; case 24: return  8;
        case 26: return  7; case 29: return  5; case 31: return  6; case 32: return 12;
        case 33: return 13; case 35: return 19; case 36: return 16; case 37: return 26;
        case 38: return 20; case 40: return 21;
        default: return -1;
    }
}

static int openPiGpioChip() {
    int fallback = -1;
    for ( int n = 0; n < 16; ++n ) {
        std::string dev = "/dev/gpiochip" + std::to_string( n );
        int fd = ::open( dev.c_str(), O_RDONLY | O_CLOEXEC );
        if ( fd < 0 ) continue;
        gpiochip_info info{};
        if ( ::ioctl( fd, GPIO_GET_CHIPINFO_IOCTL, &info ) == 0 ) {
            std::string label( info.label );
            if ( label == "pinctrl-rp1" ) {
                if ( fallback >= 0 ) ::close( fallback );
                return fd;
            }
            if ( label.rfind( "pinctrl-bcm", 0 ) == 0 && fallback < 0 ) {
                fallback = fd;
                continue;
            }
        }
        if ( fallback < 0 && n == 0 ) fallback = fd;
        else ::close( fd );
    }
    return fallback;
}

static int parseConfAddr( const JsonVal& conf, const char* key = "ADDRESS" ) {
    if ( !conf.has( key ) ) return 0;
    std::string s = conf.get( key ).asStr();
    if ( s.empty() || toUpper( s ) == "AUTO" ) return 0;
    int addr = static_cast<int>( conf.get( key ).asNum() );
    if ( addr > 0 ) return addr;
    return static_cast<int>( std::strtol( s.c_str(), nullptr, 0 ) );
}

class CharLcd {
    enum class Bus { I2C_PCF8574, I2C_MCP23008, I2C_MCP23017, I2C_NATIVE, GPIO4 };
    enum class BlType { NONE, EXPANDER, PCA9633, SGM31323, SN3193 };

    Bus     bus_        = Bus::I2C_PCF8574;
    BlType  bl_type_    = BlType::EXPANDER;
    int     fd_         = -1;
    int     lcd_addr_   = 0x27;
    int     bl_addr_    = 0;
    int     cols_       = 20;
    int     rows_       = 4;
    uint8_t mcp_iodir_  = 0x00;
    uint8_t mcp_gpio_   = 0x09;
    uint8_t mcp_latch_  = 0x00;
    std::array<uint8_t, 3> rgb_ = { 255, 255, 255 };
    bool    sgm_inited_ = false;
    bool    st7032i_    = false;
    bool    us2066_     = false;
    bool    oled_       = false; // WS0010 / RS0010 parallel/backpack OLED
    bool    cmA00_      = true;
    bool    backlight_  = true;
    bool    keep_       = true;
    std::vector<std::string> cache_;

    void writeExpanderByte( uint8_t b ) {
        if ( bus_ == Bus::I2C_PCF8574 ) {
            (void)i2cWriteBytes( fd_, lcd_addr_, &b, 1 );
        } else {
            mcp_latch_ = b;
            (void)i2cWriteReg( fd_, lcd_addr_, mcp_gpio_, b );
        }
    }

    // 3-step Enable strobe (E=0 setup -> E=1 pulse -> E=0 latch) matching RPLCD
    void writeNibble( uint8_t nib, bool rs ) {
        if ( bus_ == Bus::I2C_PCF8574 ) {
            uint8_t bl   = backlight_ ? 0x08 : 0x00;
            uint8_t data = static_cast<uint8_t>( ( ( nib & 0x0F ) << 4 ) | bl | ( rs ? 0x01 : 0x00 ) );
            writeExpanderByte( data );                  // 1. Setup RS & D4..D7 with E=0 (t_AS)
            ::usleep( 5 );
            writeExpanderByte( data | 0x04 );           // 2. Strobe E=1
            ::usleep( 50 );
            writeExpanderByte( data );                  // 3. Latch on E=0 falling edge
            ::usleep( 100 );                            // 4. Execution settle (RPLCD 100us)
        } else if ( bus_ == Bus::I2C_MCP23008 || bus_ == Bus::I2C_MCP23017 ) {
            uint8_t bl   = backlight_ ? 0x80 : 0x00;
            uint8_t data = static_cast<uint8_t>( ( ( nib & 0x0F ) << 3 ) | bl | ( rs ? 0x02 : 0x00 ) );
            writeExpanderByte( data );                  // 1. Setup with E=0
            ::usleep( 5 );
            writeExpanderByte( data | 0x04 );           // 2. Strobe E=1
            ::usleep( 50 );
            writeExpanderByte( data );                  // 3. Latch E=0
            ::usleep( 100 );
        } else if ( bus_ == Bus::GPIO4 ) {
            uint64_t bits = ( rs ? 1ULL : 0ULL );
            for ( int b = 0; b < 4; ++b )
                if ( nib & ( 1 << b ) ) bits |= ( 1ULL << ( 2 + b ) );
            gpio_v2_line_values vals{};
            vals.mask = 0x3FULL;
            vals.bits = bits;                           // 1. Setup RS & D4..D7 with E=0
            ::ioctl( fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &vals );
            ::usleep( 5 );
            vals.bits = bits | ( 1ULL << 1 );           // 2. Strobe E=1
            ::ioctl( fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &vals );
            ::usleep( 20 );
            vals.bits = bits;                           // 3. Latch E=0
            ::ioctl( fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &vals );
            ::usleep( 100 );
        }
    }

    void sendByte( uint8_t val, bool rs ) {
        if ( bus_ == Bus::I2C_NATIVE ) {
            std::array<uint8_t, 2> pkt = { static_cast<uint8_t>( rs ? 0x40 : 0x00 ), val };
            (void)i2cWriteBytes( fd_, lcd_addr_, pkt.data(), pkt.size() );
            ::usleep( 50 );
        } else {
            writeNibble( val >> 4, rs );
            writeNibble( val & 0x0F, rs );
        }
    }

    void command( uint8_t cmd ) {
        sendByte( cmd, false );
        ::usleep( ( cmd == 0x01 || cmd == 0x02 ) ? 2000 : 50 );
    }

    void setCursorRaw( int row, int col ) {
        size_t r = static_cast<size_t>( std::clamp( row, 0, rows_ - 1 ) );
        int    c = std::clamp( col, 0, cols_ - 1 );
        if ( us2066_ && rows_ > 2 ) {
            static constexpr std::array<uint8_t, 4> us_offsets = { 0x00, 0x20, 0x40, 0x60 };
            command( static_cast<uint8_t>( 0x80 | ( us_offsets.at( r ) + c ) ) );
        } else {
            const std::array<uint8_t, 4> hd_offsets = {
                0x00, 0x40, static_cast<uint8_t>( cols_ ), static_cast<uint8_t>( 0x40 + cols_ )
            };
            command( static_cast<uint8_t>( 0x80 | ( hd_offsets.at( r ) + c ) ) );
        }
    }

    void applyNativeBacklight( bool on ) {
        if ( us2066_ ) {
            command( on ? 0x0C : 0x08 );
            return;
        }
        if ( bl_type_ == BlType::PCA9633 ) {
            if ( on ) {
                (void)i2cWriteReg( fd_, bl_addr_, 0x00, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x01, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x04, rgb_.at( 0 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x03, rgb_.at( 1 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x02, rgb_.at( 2 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x08, 0xAA );
            } else {
                (void)i2cWriteReg( fd_, bl_addr_, 0x08, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x00, 0x10 );
            }
        } else if ( bl_type_ == BlType::SGM31323 ) {
            if ( !sgm_inited_ ) {
                (void)i2cWriteReg( fd_, bl_addr_, 0x00, 0x07 );
                ::usleep( 200 );
                sgm_inited_ = true;
            }
            if ( on ) {
                (void)i2cWriteReg( fd_, bl_addr_, 0x04, 0x15 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x06, rgb_.at( 0 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x07, rgb_.at( 1 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x08, rgb_.at( 2 ) );
            } else {
                (void)i2cWriteReg( fd_, bl_addr_, 0x04, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x06, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x07, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x08, 0x00 );
            }
        } else if ( bl_type_ == BlType::SN3193 ) {
            if ( on ) {
                (void)i2cWriteReg( fd_, bl_addr_, 0x00, 0x20 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x02, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x03, 0x08 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x04, rgb_.at( 0 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x05, rgb_.at( 1 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x06, rgb_.at( 2 ) );
                (void)i2cWriteReg( fd_, bl_addr_, 0x07, 0x00 );
                (void)i2cWriteReg( fd_, bl_addr_, 0x1D, 0x07 );
            } else {
                (void)i2cWriteReg( fd_, bl_addr_, 0x00, 0x01 );
            }
        } else {
            command( on ? 0x0C : 0x08 );
        }
    }

public:
    ~CharLcd() { close(); }

    bool init( const JsonVal& conf, int cols, int rows, bool cmA00 ) {
        cols_  = cols;
        rows_  = rows;
        cmA00_ = cmA00;
        cache_.assign( rows_, "" );

        if ( const auto* arr = conf.get( "RGB" ).asArr(); arr && arr->size() >= 3 ) {
            for ( size_t k = 0; k < 3; ++k )
                rgb_.at( k ) = static_cast<uint8_t>( std::clamp<int64_t>( arr->at( k ).asNum(), 0, 255 ) );
        } else if ( conf.has( "RGB" ) ) {
            (void)parseColor( conf.get( "RGB" ).asStr(), rgb_ );
        }
        if ( conf.has( "COLOR" ) ) {
            (void)parseColor( conf.get( "COLOR" ).asStr(), rgb_ );
        }

        std::string inf  = toUpper( conf.get( "INF" ).asStr() );
        std::string chip = toUpper( conf.get( "CHIP" ).asStr() );
        std::string bank = toUpper( conf.get( "BANK" ).asStr() );

        oled_ = conf.get( "OLED" ).asFlag()
             || chip.find( "WS0010" ) != std::string::npos
             || chip.find( "RS0010" ) != std::string::npos;

        if ( inf == "I2C" || inf.empty() ) {
            int port = conf.has( "PORT" ) ? static_cast<int>( conf.get( "PORT" ).asNum() ) : 1;
            int addr = parseConfAddr( conf, "ADDRESS" );

            bool want_us2066 = ( chip.find( "US2066" ) != std::string::npos
                              || chip.find( "SSD1311" ) != std::string::npos );
            bool want_st7032 = ( chip.find( "ST7032" ) != std::string::npos );
            bool want_aip    = ( chip.find( "AIP31068" ) != std::string::npos
                              || chip.find( "GROVE" ) != std::string::npos
                              || chip.find( "WAVESHARE" ) != std::string::npos );
            bool want_mcp08  = ( chip.find( "MCP23008" ) != std::string::npos );
            bool want_mcp17  = ( chip.find( "MCP23017" ) != std::string::npos );
            bool want_pcf    = ( chip.find( "PCF8574" ) != std::string::npos );
            bool need_detect = ( addr <= 0 )
                            || ( !want_us2066 && !want_st7032 && !want_aip && !want_mcp08 && !want_mcp17 && !want_pcf );

            DetectedI2c det;
            if ( need_detect ) {
                if ( ( want_st7032 || want_aip ) && addr <= 0 ) addr = 0x3E;
                auto found = detectI2cLcd( port, addr, want_us2066 );
                if ( !found ) {
                    std::fprintf( stderr, "lcdchar: auto-detect found no I2C LCD on /dev/i2c-%d\n", port );
                    return false;
                }
                det  = *found;
                addr = det.addr;
                if ( !want_us2066 && !want_st7032 && !want_aip && !want_mcp08 && !want_mcp17 && !want_pcf ) {
                    std::string dc = toUpper( det.chip );
                    want_us2066 = ( dc == "US2066" );
                    want_aip    = ( dc == "AIP31068" );
                    want_mcp08  = ( dc == "MCP23008" );
                    want_mcp17  = ( dc == "MCP23017" );
                    want_pcf    = ( dc == "PCF8574" );
                }
            }

            std::string dev = "/dev/i2c-" + std::to_string( port );
            fd_ = ::open( dev.c_str(), O_RDWR | O_CLOEXEC );
            if ( fd_ < 0 ) {
                std::fprintf( stderr, "lcdchar: cannot open %s: %s\n", dev.c_str(), std::strerror( errno ) );
                return false;
            }
            lcd_addr_ = addr;

            if ( want_us2066 || addr == 0x3C || addr == 0x3D ) {
                bus_     = Bus::I2C_NATIVE;
                us2066_  = true;
                bl_type_ = BlType::NONE;
            } else if ( want_st7032 || want_aip || addr == 0x3E ) {
                bus_     = Bus::I2C_NATIVE;
                st7032i_ = want_st7032;
                int custom_bl = parseConfAddr( conf, "BL_ADDR" );
                if ( custom_bl > 0 ) {
                    bl_addr_ = custom_bl;
                    if ( custom_bl == 0x30 )      bl_type_ = BlType::SGM31323;
                    else if ( custom_bl == 0x6B ) bl_type_ = BlType::SN3193;
                    else                          bl_type_ = BlType::PCA9633;
                } else {
                    if ( det.bl_addr == 0 ) detectCompanionBacklight( fd_, det );
                    bl_addr_ = det.bl_addr;
                    if ( det.bl_chip == "PCA9633" )       bl_type_ = BlType::PCA9633;
                    else if ( det.bl_chip == "SGM31323" ) bl_type_ = BlType::SGM31323;
                    else if ( det.bl_chip == "SN3193" )   bl_type_ = BlType::SN3193;
                    else                                  bl_type_ = BlType::NONE;
                }
            } else if ( want_mcp08 ) {
                bus_       = Bus::I2C_MCP23008;
                bl_type_   = BlType::EXPANDER;
                mcp_iodir_ = 0x00;
                mcp_gpio_  = 0x09;
                if ( !i2cWriteReg( fd_, lcd_addr_, mcp_iodir_, 0x00 ) ||
                     !i2cWriteReg( fd_, lcd_addr_, mcp_gpio_, 0x80 ) ) {
                    std::fprintf( stderr, "lcdchar: MCP23008 write failed at 0x%02x: %s\n", lcd_addr_, std::strerror( errno ) );
                    return false;
                }
                mcp_latch_ = 0x80;
            } else if ( want_mcp17 ) {
                bus_       = Bus::I2C_MCP23017;
                bl_type_   = BlType::EXPANDER;
                bool bankB = ( chip.find( "MCP23017B" ) != std::string::npos || bank == "B" );
                mcp_iodir_ = bankB ? 0x01 : 0x00;
                mcp_gpio_  = bankB ? 0x13 : 0x12;
                if ( !i2cWriteReg( fd_, lcd_addr_, mcp_iodir_, 0x00 ) ||
                     !i2cWriteReg( fd_, lcd_addr_, mcp_gpio_, 0x80 ) ) {
                    std::fprintf( stderr, "lcdchar: MCP23017 write failed at 0x%02x: %s\n", lcd_addr_, std::strerror( errno ) );
                    return false;
                }
                mcp_latch_ = 0x80;
            } else {
                bus_     = Bus::I2C_PCF8574;
                bl_type_ = BlType::EXPANDER;
                uint8_t init_latch = 0x08; // E=0, RW=0, RS=0, Backlight=ON
                if ( !i2cWriteBytes( fd_, lcd_addr_, &init_latch, 1 ) ) {
                    std::fprintf( stderr, "lcdchar: PCF8574 no ACK on %s addr 0x%02x (%d): %s\n",
                                  dev.c_str(), lcd_addr_, lcd_addr_, std::strerror( errno ) );
                    return false;
                }
            }
        } else {
            bus_     = Bus::GPIO4;
            bl_type_ = BlType::NONE;
            int chip_fd = openPiGpioChip();
            if ( chip_fd < 0 ) {
                std::fprintf( stderr, "lcdchar: failed to open /dev/gpiochip*\n" );
                return false;
            }

            const std::array<const char*, 6> keys = { "PIN_RS", "PIN_E", "P0", "P1", "P2", "P3" };
            gpio_v2_line_request req{};
            for ( size_t k = 0; k < keys.size(); ++k ) {
                int bcm = boardPinToBcm( static_cast<int>( conf.get( keys.at( k ) ).asNum() ) );
                if ( bcm < 0 ) { ::close( chip_fd ); return false; }
                req.offsets[ k ] = static_cast<uint32_t>( bcm );
            }
            req.num_lines = 6;
            int rw_bcm    = boardPinToBcm( static_cast<int>( conf.get( "PIN_RW" ).asNum() ) );
            if ( rw_bcm >= 0 ) req.offsets[ req.num_lines++ ] = static_cast<uint32_t>( rw_bcm );

            std::strncpy( req.consumer, "lcdchar", sizeof( req.consumer ) - 1 );
            req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;

            int rc = ::ioctl( chip_fd, GPIO_V2_GET_LINE_IOCTL, &req );
            ::close( chip_fd );
            if ( rc < 0 || req.fd < 0 ) return false;
            fd_ = req.fd;
        }

        // Controller Initialization (without 0x01 clear -> KeepContent)
        ::usleep( 50000 );
        if ( bus_ == Bus::I2C_NATIVE && us2066_ ) {
            int  contrast = conf.has( "CONTRAST" )
                          ? std::clamp<int>( static_cast<int>( conf.get( "CONTRAST" ).asNum() ), 0, 255 )
                          : 127;
            bool reg5v    = conf.get( "REG5V" ).asFlag();
            uint8_t rbit  = ( rows_ > 1 ) ? 0x08 : 0x00;

            command( 0x22 | rbit );
            command( 0x71 );
            sendByte( reg5v ? 0x5C : 0x00, true );
            command( 0x20 | rbit );
            command( 0x08 );
            command( 0x22 | rbit );
            command( 0x79 );
            command( 0xD5 ); command( 0x70 );
            command( 0x78 );
            command( rows_ > 2 ? 0x09 : 0x08 );
            command( 0x06 );
            command( 0x72 );
            sendByte( cmA00_ ? 0x00 : 0x04, true );
            command( 0x79 );
            command( 0xDA ); command( 0x10 );
            command( 0xDC ); command( 0x00 );
            command( 0x81 ); command( static_cast<uint8_t>( contrast ) );
            command( 0xD9 ); command( 0xF1 );
            command( 0xDB ); command( 0x40 );
            command( 0x78 );
            command( 0x20 | rbit );
            command( 0x06 );
            command( 0x80 );
            command( 0x0C );
            ::usleep( 100000 );
        } else if ( bus_ == Bus::I2C_NATIVE ) {
            if ( st7032i_ ) {
                int contrast = conf.has( "CONTRAST" )
                             ? std::clamp<int>( static_cast<int>( conf.get( "CONTRAST" ).asNum() ), 0, 63 )
                             : 40;
                bool booster = conf.has( "BOOSTER" ) ? conf.get( "BOOSTER" ).asFlag() : true;
                command( 0x38 ); ::usleep( 1000 );
                command( 0x39 ); ::usleep( 1000 );
                command( 0x14 );
                command( static_cast<uint8_t>( 0x70 | ( contrast & 0x0F ) ) );
                command( static_cast<uint8_t>( 0x50 | ( booster ? 0x04 : 0x00 ) | ( ( contrast >> 4 ) & 0x03 ) ) );
                command( 0x6C );
                ::usleep( 200000 );
            }
            command( 0x38 );
            command( 0x0C );
            command( 0x06 );
            applyNativeBacklight( true );
        } else if ( oled_ ) {
            for ( int i = 0; i < 5; ++i ) { writeNibble( 0x00, false ); ::usleep( 5000 ); }
            writeNibble( 0x02, false ); ::usleep( 5000 );
            command( cmA00_ ? 0x28 : 0x29 ); ::usleep( 1000 );
            command( 0x17 ); ::usleep( 5000 );
            command( 0x06 );
            command( 0x0C );
        } else {
            writeNibble( 0x03, false ); ::usleep( 4500 );
            writeNibble( 0x03, false ); ::usleep( 4500 );
            writeNibble( 0x03, false ); ::usleep( 150 );
            writeNibble( 0x02, false ); ::usleep( 150 );
            command( 0x28 ); // 4-bit, 2/4-line, 5x8
            command( 0x0C ); // Display ON, cursor OFF
            command( 0x06 ); // Entry mode: increment
        }

        keep_ = false;
        return true;
    }

    void createChar( uint8_t slot, const std::array<uint8_t, 8>& bitmap ) {
        command( static_cast<uint8_t>( 0x40 | ( ( slot & 0x07 ) << 3 ) ) );
        for ( size_t i = 0; i < bitmap.size(); ++i ) sendByte( bitmap.at( i ), true );
        command( 0x80 );
    }

    void setRgb( const std::array<uint8_t, 3>& rgb ) {
        rgb_ = rgb;
        if ( backlight_ && bus_ == Bus::I2C_NATIVE && !us2066_ )
            applyNativeBacklight( true );
    }

    void setBacklight( bool on ) {
        if ( backlight_ == on && bus_ != Bus::I2C_PCF8574 ) return;
        bool changed = ( backlight_ != on );
        backlight_   = on;

        if ( oled_ && changed ) {
            if ( on ) {
                command( 0x17 ); ::usleep( 5000 );
                command( 0x0C );
            } else {
                command( 0x08 );
                command( 0x13 );
            }
        }

        if ( bus_ == Bus::I2C_NATIVE ) {
            if ( changed || !us2066_ ) applyNativeBacklight( on );
        } else if ( bus_ == Bus::I2C_PCF8574 ) {
            writeExpanderByte( backlight_ ? 0x08 : 0x00 );
        } else if ( bus_ == Bus::I2C_MCP23008 || bus_ == Bus::I2C_MCP23017 ) {
            writeExpanderByte( backlight_ ? ( mcp_latch_ | 0x80 ) : ( mcp_latch_ & 0x7F ) );
        }
    }

    void clear() {
        if ( keep_ ) {
            cache_.assign( rows_, "" );
            return;
        }
        command( 0x01 );
        if ( oled_ ) ::usleep( 5000 );
        if ( oled_ || us2066_ ) command( 0x02 );
        cache_.assign( rows_, std::string( cols_, ' ' ) );
    }

    void writeAt( int row, int col, const std::string& text ) {
        if ( row < 0 || row >= rows_ || col < 0 || col >= cols_ ) return;
        size_t r   = static_cast<size_t>( row );
        size_t len = std::min<size_t>( text.size(), static_cast<size_t>( cols_ - col ) );
        if ( len == 0 ) return;

        bool cached = ( cache_.at( r ).size() == static_cast<size_t>( cols_ ) );
        if ( cached && cache_.at( r ).compare( col, len, text, 0, len ) == 0 ) return;

        setCursorRaw( row, col );
        for ( size_t i = 0; i < len; ++i )
            sendByte( static_cast<uint8_t>( text.at( i ) ), true );

        if ( cached ) cache_.at( r ).replace( col, len, text, 0, len );
        else if ( col == 0 && len == static_cast<size_t>( cols_ ) ) cache_.at( r ) = text.substr( 0, cols_ );
    }

    void writeRow( int row, const std::string& text ) {
        std::string padded = text;
        if ( padded.size() < static_cast<size_t>( cols_ ) )
            padded.append( cols_ - padded.size(), ' ' );
        else if ( padded.size() > static_cast<size_t>( cols_ ) )
            padded.resize( cols_ );
        writeAt( row, 0, padded );
    }

    void close() {
        if ( fd_ >= 0 ) { ::close( fd_ ); fd_ = -1; }
    }
};

// ---------------------------------------------------------------------------
// Custom glyphs & text helpers
// ---------------------------------------------------------------------------
static constexpr std::array<std::array<uint8_t, 8>, 6> GLYPHS = {{
    { 0b00000, 0b11011, 0b11011, 0b11011, 0b11011, 0b11011, 0b00000, 0b00000 }, // 0: pause
    { 0b10000, 0b11000, 0b11100, 0b11110, 0b11100, 0b11000, 0b10000, 0b00000 }, // 1: play
    { 0b00000, 0b11111, 0b11111, 0b11111, 0b11111, 0b11111, 0b00000, 0b00000 }, // 2: stop
    { 0b11111, 0b11011, 0b11011, 0b00000, 0b11011, 0b11011, 0b11111, 0b11111 }, // 3: logo L
    { 0b01110, 0b10110, 0b10110, 0b01110, 0b01110, 0b10110, 0b11010, 0b11100 }, // 4: logo R
    { 0b00000, 0b00000, 0b00000, 0b00011, 0b00011, 0b00000, 0b00000, 0b00000 }, // 5: dot
}};

static const std::string DOTS( "\x05  \x05  \x05", 7 );

static std::string iconFor( const std::string& state ) {
    if ( state == "pause" ) return std::string( "\x00 ", 2 );
    if ( state == "play" )  return std::string( "\x01 ", 2 );
    return std::string( "\x02 ", 2 );
}

static void appendFolded( std::string& out, uint32_t cp, bool cmA00 ) {
    if ( cp < 0x20 || cp == 0xA0 ) { out.push_back( ' ' ); return; }
    if ( cp < 0x7F )               { out.push_back( static_cast<char>( cp ) ); return; }
    if ( cp >= 0x0300 && cp <= 0x036F ) return;

    switch ( cp ) {
        case 0x2018: case 0x2019: case 0x201A: out.push_back( '\'' ); return;
        case 0x201C: case 0x201D: case 0x201E: out.push_back( '"' );  return;
        case 0x2013: case 0x2014: case 0x2212: out.push_back( '-' );  return;
        case 0x2026: out.append( "..." ); return;
        default: break;
    }

    if ( !cmA00 && cp >= 0xA1 && cp <= 0xFF ) {
        out.push_back( static_cast<char>( cp ) );
        return;
    }

    static constexpr std::array<const char*, 64> lat1 = {
        "A","A","A","A","A","A","AE","C","E","E","E","E","I","I","I","I",
        "D","N","O","O","O","O","O","x","O","U","U","U","U","Y","TH","ss",
        "a","a","a","a","a","a","ae","c","e","e","e","e","i","i","i","i",
        "d","n","o","o","o","o","o","/","o","u","u","u","u","y","th","y"
    };
    if ( cp >= 0xC0 && cp <= 0xFF ) { out.append( lat1.at( cp - 0xC0 ) ); return; }
    switch ( cp ) {
        case 0x0100: case 0x0102: case 0x0104: out.push_back( 'A' ); return;
        case 0x0101: case 0x0103: case 0x0105: out.push_back( 'a' ); return;
        case 0x0106: case 0x0108: case 0x010C: out.push_back( 'C' ); return;
        case 0x0107: case 0x0109: case 0x010D: out.push_back( 'c' ); return;
        case 0x010E: case 0x0110: out.push_back( 'D' ); return;
        case 0x010F: case 0x0111: out.push_back( 'd' ); return;
        case 0x0112: case 0x0116: case 0x0118: case 0x011A: out.push_back( 'E' ); return;
        case 0x0113: case 0x0117: case 0x0119: case 0x011B: out.push_back( 'e' ); return;
        case 0x0141: out.push_back( 'L' ); return;
        case 0x0142: out.push_back( 'l' ); return;
        case 0x0143: case 0x0147: out.push_back( 'N' ); return;
        case 0x0144: case 0x0148: out.push_back( 'n' ); return;
        case 0x0152: out.append( "OE" ); return;
        case 0x0153: out.append( "oe" ); return;
        case 0x0158: out.push_back( 'R' ); return;
        case 0x0159: out.push_back( 'r' ); return;
        case 0x015A: case 0x015E: case 0x0160: out.push_back( 'S' ); return;
        case 0x015B: case 0x015F: case 0x0161: out.push_back( 's' ); return;
        case 0x016E: case 0x0170: out.push_back( 'U' ); return;
        case 0x016F: case 0x0171: out.push_back( 'u' ); return;
        case 0x0179: case 0x017B: case 0x017D: out.push_back( 'Z' ); return;
        case 0x017A: case 0x017C: case 0x017E: out.push_back( 'z' ); return;
        default: out.push_back( '?' ); return;
    }
}

static std::string clean( const std::string& s, bool cmA00 ) {
    std::string out;
    out.reserve( s.size() );
    size_t i = 0;
    while ( i < s.size() ) {
        uint8_t b0 = static_cast<uint8_t>( s.at( i ) );
        uint32_t cp = 0;
        if ( b0 < 0x80 ) { cp = b0; ++i; }
        else if ( ( b0 & 0xE0 ) == 0xC0 && i + 1 < s.size() ) {
            cp = ( ( b0 & 0x1F ) << 6 ) | ( static_cast<uint8_t>( s.at( i + 1 ) ) & 0x3F );
            i += 2;
        } else if ( ( b0 & 0xF0 ) == 0xE0 && i + 2 < s.size() ) {
            cp = ( ( b0 & 0x0F ) << 12 ) | ( ( static_cast<uint8_t>( s.at( i + 1 ) ) & 0x3F ) << 6 )
               | ( static_cast<uint8_t>( s.at( i + 2 ) ) & 0x3F );
            i += 3;
        } else if ( ( b0 & 0xF8 ) == 0xF0 && i + 3 < s.size() ) {
            cp = ( ( b0 & 0x07 ) << 18 ) | ( ( static_cast<uint8_t>( s.at( i + 1 ) ) & 0x3F ) << 12 )
               | ( ( static_cast<uint8_t>( s.at( i + 2 ) ) & 0x3F ) << 6 )
               | ( static_cast<uint8_t>( s.at( i + 3 ) ) & 0x3F );
            i += 4;
        } else { ++i; continue; }
        appendFolded( out, cp, cmA00 );
    }
    return out;
}

static std::string padCols( const std::string& s, int cols ) {
    if ( static_cast<int>( s.size() ) >= cols ) return s.substr( 0, cols );
    return s + std::string( cols - s.size(), ' ' );
}

static std::vector<std::string> wrapPages( const std::string& text, int cols ) {
    if ( static_cast<int>( text.size() ) <= cols )
        return { padCols( text, cols ) };

    std::vector<std::string> words;
    std::istringstream iss( text );
    std::string w;
    while ( iss >> w ) words.push_back( std::move( w ) );
    if ( words.empty() ) return { std::string( cols, ' ' ) };

    std::vector<std::string> pages;
    std::string cur;
    size_t idx = 0;

    while ( idx < words.size() ) {
        bool sub     = !pages.empty();
        int  cap     = sub ? ( cols - 1 ) : cols;
        std::string& word = words.at( idx );

        if ( cur.empty() ) {
            if ( static_cast<int>( word.size() ) <= cap ) {
                cur = ( sub ? " " : "" ) + word;
                ++idx;
            } else {
                pages.push_back( padCols( ( sub ? " " : "" ) + word.substr( 0, cap ), cols ) );
                word.erase( 0, cap );
            }
        } else if ( static_cast<int>( cur.size() + 1 + word.size() ) <= cols ) {
            cur += ' ';
            cur += word;
            ++idx;
        } else {
            pages.push_back( padCols( cur, cols ) );
            cur.clear();
        }
    }
    if ( !cur.empty() ) pages.push_back( padCols( cur, cols ) );
    return pages;
}

static std::string second2hms( int64_t sec ) {
    if ( sec < 0 ) sec = 0;
    int64_t h = sec / 3600;
    int64_t r = sec % 3600;
    int64_t m = r / 60;
    int64_t s = r % 60;
    std::array<char, 32> buf{};
    if ( h > 0 ) std::snprintf( buf.data(), buf.size(), "%lld:%02lld:%02lld", (long long)h, (long long)m, (long long)s );
    else if ( m > 0 ) std::snprintf( buf.data(), buf.size(), "%lld:%02lld", (long long)m, (long long)s );
    else std::snprintf( buf.data(), buf.size(), "%lld", (long long)s );
    return buf.data();
}

static std::string volumeString( const JsonVal& v ) {
    if ( v.isNull() || ( v.isBool() && !v.asFlag() ) ) return "   ";
    std::string s = trim( v.asStr() );
    if ( s.empty() ) return "   ";
    if ( s.size() < 3 ) s.insert( 0, 3 - s.size(), ' ' );
    return s.substr( s.size() - 3, 3 );
}

static std::string volumeStringStr( const std::string& raw ) {
    std::string s = trim( raw );
    if ( s.empty() ) return "   ";
    if ( s.size() < 3 ) s.insert( 0, 3 - s.size(), ' ' );
    return s.substr( s.size() - 3, 3 );
}

// ---------------------------------------------------------------------------
// Playback State & Display Drawing
// ---------------------------------------------------------------------------
struct State {
    bool   play      = false;
    bool   logo      = false;
    std::string state = "stop";
    std::vector<std::vector<std::string>> pages;
    size_t num_pages = 1;
    std::string progress;
    std::string total;
    int64_t elapsed  = 0;
    int64_t duration = 0;
    std::string volume = "   ";
};

static std::vector<std::string> makeLogoLines( int cols, int rows ) {
    std::string spaces( ( cols - 6 ) / 2 + 1, ' ' );
    std::string ra = spaces + std::string( "\x03\x04", 2 );
    std::string tx = spaces + "rAudio";
    std::vector<std::string> lines;
    if ( rows > 2 ) lines.emplace_back( "" );
    lines.push_back( ra );
    lines.push_back( tx );
    while ( static_cast<int>( lines.size() ) < rows ) lines.emplace_back( "" );
    return lines;
}

static void drawLogo( CharLcd& lcd, const std::vector<std::string>& logo_lines ) {
    for ( size_t r = 0; r < logo_lines.size(); ++r )
        lcd.writeRow( static_cast<int>( r ), logo_lines.at( r ) );
}

static State emptyState( int cols, int rows ) {
    State st;
    st.pages.assign( rows - 1, { std::string( cols, ' ' ) } );
    return st;
}

static std::optional<State> readStatus( int cols, int rows, bool cmA00, const std::vector<std::string>& logo_lines ) {
    auto j = loadJsonFile( FILE_STATUS );
    if ( !j ) return std::nullopt;

    State st;
    st.volume = volumeString( j->get( "volume" ) );

    if ( !j->get( "pllength" ).isNull() && j->get( "pllength" ).asNum() == 0 ) {
        st.logo = true;
        for ( const auto& l : logo_lines ) st.pages.push_back( { padCols( l, cols ) } );
        return st;
    }

    st.state = j->get( "state" ).asStr();
    if ( st.state.empty() ) st.state = "stop";
    st.play  = j->has( "play" ) ? j->get( "play" ).asFlag() : ( st.state == "play" );

    std::string file    = j->get( "file" ).asStr();
    std::string station = j->get( "station" ).asStr();
    std::string Artist  = j->get( "Artist" ).asStr();
    std::string Title   = j->get( "Title" ).asStr();
    std::string Album   = j->get( "Album" ).asStr();

    if ( j->get( "webradio" ).asFlag() ) {
        if ( !station.empty() ) {
            if ( Album.empty() )  Album  = !Artist.empty() ? ( "(" + station + ")" ) : file;
            if ( Artist.empty() ) Artist = station;
        } else if ( Album.empty() ) {
            Album = file;
        }
    } else if ( ( Title.empty() || Album.empty() ) && !file.empty() ) {
        fs::path p( file );
        if ( Title.empty() ) Title = p.stem().string();
        if ( Album.empty() ) Album = p.parent_path().filename().string();
    }

    auto prep = [&]( const std::string& s ) {
        std::string t = trim( clean( s, cmA00 ) );
        return t.empty() ? DOTS : t;
    };
    Artist = prep( Artist );
    Title  = prep( Title );
    Album  = prep( Album );

    std::vector<std::string> lines;
    if ( rows == 2 ) lines.push_back( st.state != "stop" ? Title : "" );
    else             lines = { Artist, Title, Album };

    st.num_pages = 1;
    for ( const auto& l : lines ) {
        auto wp      = wrapPages( l, cols );
        st.num_pages = std::max( st.num_pages, wp.size() );
        st.pages.push_back( std::move( wp ) );
    }

    int64_t Time      = j->get( "Time" ).asNum();
    int64_t timestamp = j->get( "timestamp" ).asNum();
    int64_t now_ms    = std::chrono::duration_cast<Ms>(
                            std::chrono::system_clock::now().time_since_epoch() ).count();
    int64_t lag       = ( st.play && timestamp > 0 )
                            ? std::max<int64_t>( 0, std::llround( ( now_ms - timestamp ) / 1000.0 ) )
                            : 0;
    int64_t elapsed   = j->get( "elapsed" ).asNum() + lag;
    if ( Time > 0 && elapsed > Time ) elapsed = Time;

    st.elapsed  = elapsed;
    st.duration = Time;

    std::string slash = Time ? ( cols > 16 ? " / " : "/" ) : "";
    std::string total = Time ? second2hms( Time ) : "";
    if ( st.state == "stop" ) {
        st.progress = total;
        st.total.clear();
    } else {
        st.total    = slash + total;
        st.progress = elapsed ? ( second2hms( elapsed ) + st.total ) : "";
    }
    return st;
}

static std::optional<State> loadStatusWithRetry( int cols, int rows, bool cmA00, const std::vector<std::string>& logo_lines ) {
    for ( int i = 0; i < 3; ++i ) {
        if ( auto st = readStatus( cols, rows, cmA00, logo_lines ) ) return st;
        ::usleep( 300000 );
    }
    return std::nullopt;
}

static void drawLines( CharLcd& lcd, const State& st, size_t page, int cols ) {
    std::string blank( cols, ' ' );
    for ( size_t r = 0; r < st.pages.size(); ++r ) {
        const auto& rp   = st.pages.at( r );
        const auto& line = ( page < rp.size() ) ? rp.at( page ) : blank;
        lcd.writeRow( static_cast<int>( r ), line );
    }
}

static void draw( CharLcd& lcd, const State& st, int cols, int rows ) {
    drawLines( lcd, st, 0, cols );
    if ( st.logo ) return;

    int width = cols - 5;
    std::string bottom = iconFor( st.state ) + padCols( st.progress, width ) + padCols( st.volume, 3 );
    lcd.writeRow( rows - 1, bottom );
}

static int openFifo() {
    struct stat sb{};
    if ( ::stat( FIFO_PATH, &sb ) == 0 && !S_ISFIFO( sb.st_mode ) )
        ::unlink( FIFO_PATH );
    if ( ::stat( FIFO_PATH, &sb ) != 0 ) {
        fs::create_directories( fs::path( FIFO_PATH ).parent_path() );
        ::mkfifo( FIFO_PATH, 0666 );
    }
    ::chmod( FIFO_PATH, 0666 );
    return ::open( FIFO_PATH, O_RDWR | O_NONBLOCK | O_CLOEXEC );
}

// ---------------------------------------------------------------------------
// Main Daemon & CLI Auto-Detect Entrypoint
// ---------------------------------------------------------------------------
int main( int argc, char** argv ) {
    if ( argc > 1 && ( std::strcmp( *( argv + 1 ), "--detect" ) == 0 || std::strcmp( *( argv + 1 ), "-d" ) == 0 ) ) {
        std::vector<int> ports;
        if ( argc > 2 ) ports.push_back( std::atoi( *( argv + 2 ) ) );
        else            ports = listI2cPorts();

        std::vector<DetectedI2c> found;
        for ( int p : ports ) scanPortLcds( p, found );

        std::printf( "[" );
        for ( size_t i = 0; i < found.size(); ++i ) {
            const auto& d = found.at( i );
            std::array<char, 16> bl_hex{};
            if ( d.bl_addr > 0 ) std::snprintf( bl_hex.data(), bl_hex.size(), "0x%02x", d.bl_addr );
            std::printf(
                "%s{\"port\":%d,\"address\":%d,\"address_hex\":\"0x%02x\",\"chip\":\"%s\","
                "\"backlight_chip\":\"%s\",\"backlight_addr\":\"%s\"}",
                ( i ? "," : "" ), d.port, d.addr, d.addr, d.chip.c_str(),
                d.bl_chip.c_str(), bl_hex.data()
            );
        }
        std::printf( "]\n" );
        return found.empty() ? 1 : 0;
    }

    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigemptyset( &sa.sa_mask );
    sa.sa_flags = 0;
    sigaction( SIGTERM, &sa, nullptr );
    sigaction( SIGINT,  &sa, nullptr );

    auto conf = loadJsonFile( FILE_CONF );
    if ( !conf ) {
        std::fprintf( stderr, "lcdchar: failed to read %s\n", FILE_CONF );
        return 1;
    }

    const int  COLS       = std::max<int>( 16, static_cast<int>( conf->get( "COLS" ).asNum() ) );
    const int  ROWS       = ( COLS < 20 ) ? 2 : 4;
    const bool cmA00      = ( conf->get( "CHARMAP" ).asStr() == "A00" );
    const bool BACKLIGHT  = conf->get( "BACKLIGHT" ).asFlag();
    const auto LOGO_LINES = makeLogoLines( COLS, ROWS );

    CharLcd lcd;
    if ( !lcd.init( *conf, COLS, ROWS, cmA00 ) ) {
        std::fprintf( stderr, "lcdchar: failed to initialize LCD hardware\n" );
        return 1;
    }
    for ( size_t i = 0; i < GLYPHS.size(); ++i )
        lcd.createChar( static_cast<uint8_t>( i ), GLYPHS.at( i ) );

    int fifo_fd = openFifo();
    if ( fifo_fd < 0 ) {
        std::fprintf( stderr, "lcdchar: failed to open FIFO %s\n", FIFO_PATH );
        return 1;
    }

    State st = loadStatusWithRetry( COLS, ROWS, cmA00, LOGO_LINES ).value_or( emptyState( COLS, ROWS ) );
    lcd.setBacklight( true );

    bool              clock_active = false;
    Clock::time_point next_tick{};
    int64_t           sec         = 0;
    size_t            page        = 0;
    int               pause_ticks = 3;

    auto startClock = [&]() {
        clock_active = !st.logo && ( st.play || st.num_pages > 1 );
        if ( clock_active ) {
            sec         = st.elapsed;
            page        = 0;
            pause_ticks = 3;
            next_tick  = Clock::now() + Ms( 1000 );
        }
    };

    if ( st.play ) {
        draw( lcd, st, COLS, ROWS );
        startClock();
    } else {
        lcd.clear();
        drawLogo( lcd, LOGO_LINES );
        st.logo = true;
    }

    std::optional<Clock::time_point> idle_deadline;
    auto resetIdle = [&]() {
        if ( BACKLIGHT && !st.play )
            idle_deadline = Clock::now() + std::chrono::seconds( BACKLIGHT_OFF_DELAY );
        else
            idle_deadline.reset();
    };
    resetIdle();

    std::string fifo_buf;

    while ( g_running ) {
        auto now        = Clock::now();
        int  timeout_ms = -1;

        if ( clock_active ) {
            auto d = std::chrono::duration_cast<Ms>( next_tick - now ).count();
            timeout_ms = static_cast<int>( std::max<int64_t>( 0, d ) );
        }
        if ( idle_deadline ) {
            auto d = std::chrono::duration_cast<Ms>( *idle_deadline - now ).count();
            int id_ms  = static_cast<int>( std::max<int64_t>( 0, d ) );
            timeout_ms = ( timeout_ms < 0 ) ? id_ms : std::min( timeout_ms, id_ms );
        }

        pollfd pfd{ fifo_fd, POLLIN, 0 };
        int rc = ::poll( &pfd, 1, timeout_ms );
        if ( rc < 0 ) {
            if ( errno == EINTR ) continue;
            break;
        }

        now = Clock::now();

        if ( idle_deadline && now >= *idle_deadline ) {
            clock_active = false;
            lcd.setBacklight( false );
            idle_deadline.reset();
        }

        if ( pfd.revents & POLLIN ) {
            std::array<char, 4096> tmp{};
            while ( true ) {
                ssize_t n = ::read( fifo_fd, tmp.data(), tmp.size() );
                if ( n <= 0 ) break;
                fifo_buf.append( tmp.data(), static_cast<size_t>( n ) );
            }
            std::vector<std::string> cmds;
            size_t pos = 0;
            while ( ( pos = fifo_buf.find( '\n' ) ) != std::string::npos ) {
                cmds.push_back( trim( fifo_buf.substr( 0, pos ) ) );
                fifo_buf.erase( 0, pos + 1 );
            }
            if ( fifo_buf.size() > 4096 ) fifo_buf.erase( 0, fifo_buf.size() - 4096 );

            if ( !cmds.empty() ) {
                std::string action, text, volume, color_arg;
                for ( const auto& cmd : cmds ) {
                    if ( cmd.empty() ) continue;
                    size_t sp        = cmd.find( ' ' );
                    std::string name = ( sp == std::string::npos ) ? cmd : cmd.substr( 0, sp );
                    std::string arg  = ( sp == std::string::npos ) ? ""  : trim( cmd.substr( sp + 1 ) );

                    if ( name == "status" )                  { action = "status"; text.clear(); volume.clear(); }
                    else if ( name == "volume" && !arg.empty() ) { volume = arg; }
                    else if ( ( name == "rgb" || name == "color" ) && !arg.empty() ) { color_arg = arg; }
                    else if ( cmd == "off" || cmd == "logo" || cmd == "clear" ) { action = cmd; text.clear(); volume.clear(); }
                    else if ( name == "text" )               { action = "text"; text = arg; volume.clear(); }
                    else                                     { action = "text"; text = cmd; volume.clear(); }
                }

                if ( !color_arg.empty() ) {
                    std::array<uint8_t, 3> rgb{};
                    if ( parseColor( color_arg, rgb ) ) {
                        lcd.setRgb( rgb );
                        if ( action != "off" ) {
                            lcd.setBacklight( true );
                            resetIdle();
                        }
                    }
                }

                if ( action == "off" ) {
                    clock_active = false;
                    lcd.setBacklight( false );
                    idle_deadline.reset();
                } else if ( action == "logo" || action == "clear" || action == "text" ) {
                    clock_active = false;
                    st.play      = false;
                    st.logo      = true;
                    lcd.setBacklight( true );
                    lcd.clear();
                    if ( action == "logo" )      drawLogo( lcd, LOGO_LINES );
                    else if ( action == "text" ) lcd.writeRow( ROWS - 1, clean( text, cmA00 ).substr( 0, COLS ) );
                    resetIdle();
                } else {
                    if ( action == "status" ) {
                        clock_active = false;
                        if ( auto loaded = loadStatusWithRetry( COLS, ROWS, cmA00, LOGO_LINES ) )
                            st = std::move( *loaded );
                    }
                    if ( !volume.empty() ) st.volume = volumeStringStr( volume );

                    if ( action == "status" ) {
                        lcd.setBacklight( true );
                        draw( lcd, st, COLS, ROWS );
                        startClock();
                        resetIdle();
                    } else if ( !volume.empty() && !st.logo ) {
                        lcd.setBacklight( true );
                        lcd.writeAt( ROWS - 1, COLS - 3, st.volume );
                        resetIdle();
                        if ( !clock_active ) startClock();
                    }
                }
            }
        }

        if ( clock_active && now >= next_tick ) {
            next_tick += Ms( 1000 );
            if ( next_tick <= now ) next_tick = now + Ms( 1000 );

            if ( st.play ) {
                ++sec;
                if ( st.duration > 0 && sec > st.duration ) sec = st.duration;
                int width = COLS - 5;
                std::string el_str = sec ? ( second2hms( sec ) + st.total ) : "";
                lcd.writeAt( ROWS - 1, 2, padCols( el_str, width ) );
            }
            if ( st.num_pages > 1 ) {
                if ( pause_ticks > 0 ) {
                    --pause_ticks;
                } else {
                    page = ( page + 1 ) % st.num_pages;
                    drawLines( lcd, st, page, COLS );
                    pause_ticks = ( page == 0 ) ? 3 : 1;
                }
            }
        }
    }

    ::close( fifo_fd );
    ::unlink( FIFO_PATH );
    lcd.setBacklight( true );
    lcd.clear();
    drawLogo( lcd, LOGO_LINES );
    lcd.close();
    return 0;
}
