#pragma once
// Minimal RFC 6455 WebSocket framing plus the SHA-1/base64 needed for the
// HTTP upgrade. Used by the relay (Render only exposes HTTP/WebSocket) and by
// LanSession's WebSocket relay client.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace br::ws {
inline uint32_t rol(uint32_t v,int n) { return (v<<n)|(v>>(32-n)); }

inline void sha1(const uint8_t* data,size_t len,uint8_t out[20]) {
    uint32_t h0=0x67452301u,h1=0xEFCDAB89u,h2=0x98BADCFEu,h3=0x10325476u,h4=0xC3D2E1F0u;
    std::vector<uint8_t> msg(data,data+len);
    const uint64_t bits=uint64_t(len)*8;
    msg.push_back(0x80);
    while (msg.size()%64!=56) msg.push_back(0);
    for (int i=7;i>=0;--i) msg.push_back(uint8_t(bits>>(i*8)));
    for (size_t chunk=0;chunk<msg.size();chunk+=64) {
        uint32_t w[80]{};
        for (int i=0;i<16;++i)
            w[i]=(uint32_t(msg[chunk+i*4])<<24)|(uint32_t(msg[chunk+i*4+1])<<16)|
                 (uint32_t(msg[chunk+i*4+2])<<8)|uint32_t(msg[chunk+i*4+3]);
        for (int i=16;i<80;++i) w[i]=rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
        uint32_t a=h0,b=h1,c=h2,d=h3,e=h4;
        for (int i=0;i<80;++i) {
            uint32_t f,k;
            if (i<20) { f=(b&c)|((~b)&d); k=0x5A827999u; }
            else if (i<40) { f=b^c^d; k=0x6ED9EBA1u; }
            else if (i<60) { f=(b&c)|(b&d)|(c&d); k=0x8F1BBCDCu; }
            else { f=b^c^d; k=0xCA62C1D6u; }
            const uint32_t temp=rol(a,5)+f+e+k+w[i];
            e=d; d=c; c=rol(b,30); b=a; a=temp;
        }
        h0+=a; h1+=b; h2+=c; h3+=d; h4+=e;
    }
    const uint32_t h[5]={h0,h1,h2,h3,h4};
    for (int i=0;i<5;++i) for (int j=0;j<4;++j) out[i*4+j]=uint8_t(h[i]>>(24-j*8));
}

inline std::string base64(const uint8_t* data,size_t len) {
    static constexpr char table[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i=0;i<len;i+=3) {
        const uint32_t v=(uint32_t(data[i])<<16)|
            (i+1<len ? uint32_t(data[i+1])<<8 : 0)|
            (i+2<len ? uint32_t(data[i+2]) : 0);
        out.push_back(table[(v>>18)&63]);
        out.push_back(table[(v>>12)&63]);
        out.push_back(i+1<len ? table[(v>>6)&63] : '=');
        out.push_back(i+2<len ? table[v&63] : '=');
    }
    return out;
}

inline std::string acceptKey(const std::string& clientKey) {
    static constexpr char guid[]="258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const std::string input=clientKey+guid;
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(input.data()),input.size(),digest);
    return base64(digest,sizeof(digest));
}

// One unmasked/masked binary frame.
inline void appendFrame(std::vector<uint8_t>& out,const uint8_t* data,size_t len,bool mask) {
    out.push_back(0x82);  // FIN + binary
    const uint8_t maskBit=mask ? 0x80 : 0;
    if (len<126) out.push_back(uint8_t(maskBit|len));
    else if (len<=0xFFFF) {
        out.push_back(uint8_t(maskBit|126));
        out.push_back(uint8_t(len>>8)); out.push_back(uint8_t(len));
    } else {
        out.push_back(uint8_t(maskBit|127));
        for (int i=7;i>=0;--i) out.push_back(uint8_t(uint64_t(len)>>(i*8)));
    }
    if (!mask) { out.insert(out.end(),data,data+len); return; }
    static uint32_t state=0x9e3779b9u;
    state^=state<<13; state^=state>>17; state^=state<<5;
    uint8_t key[4]={uint8_t(state),uint8_t(state>>8),uint8_t(state>>16),uint8_t(state>>24)};
    out.insert(out.end(),key,key+4);
    for (size_t i=0;i<len;++i) out.push_back(data[i]^key[i%4]);
}

// Incremental frame parser. Complete data messages are kept in `messages`;
// ping/close frames are reported in `control` for the caller to answer.
class Parser {
public:
    std::vector<std::vector<uint8_t>> messages;
    std::vector<std::pair<int,std::vector<uint8_t>>> control;  // opcode, payload
    bool closed{};
    void feed(const uint8_t* data,size_t len) {
        if (closed) return;
        buffer_.insert(buffer_.end(),data,data+len);
        while (!closed && parseOne()) {}
    }
private:
    std::vector<uint8_t> buffer_, partial_;
    int opcode_{-1};
    bool parseOne() {
        if (buffer_.size()<2) return false;
        const uint8_t b0=buffer_[0], b1=buffer_[1];
        const bool fin=(b0&0x80)!=0;
        const int op=b0&0x0f;
        const bool masked=(b1&0x80)!=0;
        uint64_t len=b1&0x7f;
        size_t at=2;
        if (len==126) {
            if (buffer_.size()<4) return false;
            len=(uint64_t(buffer_[2])<<8)|buffer_[3]; at=4;
        } else if (len==127) {
            if (buffer_.size()<10) return false;
            len=0; for (int i=0;i<8;++i) len=(len<<8)|buffer_[2+i];
            at=10;
        }
        if (len>(1u<<20)) { closed=true; return false; }
        size_t maskAt=at;
        if (masked) { if (buffer_.size()<at+4) return false; at+=4; }
        if (buffer_.size()<at+size_t(len)) return false;
        std::vector<uint8_t> payload(buffer_.begin()+std::ptrdiff_t(at),buffer_.begin()+std::ptrdiff_t(at+len));
        if (masked) for (size_t i=0;i<payload.size();++i) payload[i]^=buffer_[maskAt+(i%4)];
        buffer_.erase(buffer_.begin(),buffer_.begin()+std::ptrdiff_t(at+len));
        if (op==0x8) { control.push_back({op,payload}); closed=true; return true; }
        if (op==0x9) { control.push_back({op,payload}); return true; }
        if (op==0xA) return true;
        if (op!=0) { opcode_=op; partial_=std::move(payload); }
        else partial_.insert(partial_.end(),payload.begin(),payload.end());
        if (fin) {
            messages.push_back(std::move(partial_));
            partial_.clear(); opcode_=-1;
        }
        return true;
    }
};
}
