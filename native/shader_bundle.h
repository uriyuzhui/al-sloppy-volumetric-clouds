// ASVC shader bundle v1. Little-endian header, fixed-size index and independently
// compressed passes. Read only the active profile. No device calls on the loader thread.
#pragma once

static bool validShader(ID3DBlob* blob,const char* profile) {
    auto bytes=(const uint8_t*)blob->GetBufferPointer();
    size_t size=blob->GetBufferSize();
    uint32_t length;
    if (size<32 || memcmp(bytes,"DXBC",4)) return false;
    memcpy(&length,bytes+24,4);
    if (length!=size) return false;
    Ref<ID3D11ShaderReflection> reflection;
    D3D11_SHADER_DESC desc={};
    return SUCCEEDED(D3DReflect(bytes,size,IID_ID3D11ShaderReflection,(void**)&reflection.p))
        && SUCCEEDED(reflection->GetDesc(&desc))
        && desc.Version==(profile[0]=='v' ? 0x10050u : 0x50u);
}

static uint32_t shaderChecksum(ShaderKey key,ID3DBlob* blob) {
    return asvc_zlib::adler32((const uint8_t*)&key,sizeof key) ^
           asvc_zlib::adler32((const uint8_t*)blob->GetBufferPointer(),blob->GetBufferSize());
}

struct ShaderBundle {
    struct Entry {
        ShaderKey key;
        uint32_t offset, packed, size, checksum;
    };
    static_assert(sizeof(Entry)==32,"Shader bundle index layout");
    FILE* file=nullptr;
    Entry entries[64];
    uint32_t count=0;
    long length=0;
    unsigned hits=0, local=0, rebuilt=0, saved=0;
    const char* status="missing or unreadable";
    ~ShaderBundle() { if (file) fclose(file); }

    void open() {
        wchar_t path[MAX_PATH];
        if (!modulePath(path,MAX_PATH,L"\\asvc.shaders")) return;
        file=_wfopen(path,L"rb");
        if (!file || fseek(file,0,SEEK_END)) return;
        status="invalid header";
        length=ftell(file);
        char header[8];
        uint32_t n;
        if (length<12 || fseek(file,0,SEEK_SET) || fread(header,8,1,file)!=1 ||
            memcmp(header,"ASVCDX01",8) || fread(&n,4,1,file)!=1 || !n || n>64 ||
            fread(entries,sizeof(Entry),n,file)!=n) return;
        count=n;
        status="loaded";
    }

    bool read(ShaderKey key,const char* profile,Ref<ID3DBlob>& out) {
        for (uint32_t i=0;i<count;i++) {
            const Entry& e=entries[i];
            if (key.lo!=e.key.lo || key.hi!=e.key.hi) continue;
            const char* previous=status;
            status="has damaged entries";
            if (e.size<=32 || e.size>=16*1024*1024 || e.packed<6 || e.packed>16*1024*1024 ||
                e.offset<12+count*sizeof(Entry) || uint64_t(e.offset)+e.packed>uint64_t(length) ||
                fseek(file,e.offset,SEEK_SET)) return false;
            auto packed=(uint8_t*)malloc(e.packed);
            if (!packed) return false;
            Ref<ID3DBlob> blob;
            size_t decoded=0;
            bool ok=fread(packed,1,e.packed,file)==e.packed &&
                (asvc_zlib::adler32((const uint8_t*)&e,28)^asvc_zlib::adler32(packed,e.packed))==e.checksum &&
                SUCCEEDED(D3DCreateBlob(e.size,&blob.p)) &&
                asvc_zlib::inflateZlib(packed,e.packed,(uint8_t*)blob->GetBufferPointer(),e.size,&decoded) &&
                decoded==e.size && validShader(blob.p,profile);
            free(packed);
            if (ok) { out.take(blob); ++hits; status=previous; }
            return ok;
        }
        if (count && !strcmp(status,"loaded")) status="does not match the active shader source or settings";
        return false;
    }
};
