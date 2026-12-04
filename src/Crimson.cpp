#include "Crimson.h"
#include "ImguiHelper.h"
#include "imgui_internal.h"

/*
 * crimson_cd32.h  --  Red Lion Crimson 3.x database file (.cd32)
 *                     read, edit, rename tags, write
 *
 * Reverse-engineered from Well_6_20261028.cd32 (Crimson 3.2, Build 1056,
 * C3Data Version 3200, System Format 4018). Everything marked "observed" was
 * checked against that file; anything marked "inferred" is a best guess.
 *
 * QUICK START
 *   CdNode* root = nullptr;
 *   if (!CdLoad("in.cd32", &root)) { ... }           // read + parse
 *   ... edit root ...
 *   CdSave(root, "out.cd32");                         // serialize + compress
 *   CdNodeDestroy(root);                              // frees the whole tree
 *
 *   Lower level:  CdDecompress() / CdTreeParse()
 *                 CdTreeSerialize() / CdCompress()
 *   Rename a PLC tag everywhere: see "Tag index + rename-everywhere".
 *
 * CONVENTIONS
 *   - No exceptions. Functions that can fail return bool (false = failed)
 *     and hand results back through pointer out-parameters.
 *   - Corrupt input / programming errors go through the VALIDATE_* macros
 *     (assert + log + return).  Bad user input to CdTagsRename() does NOT
 *     assert; it returns false with the reasons in CdRenameReport.errors.
 *   - Uses the project's u8..u64 / i8..i64 types, ASSERT, VERIFY,
 *     VALIDATE_V, VALIDATE_VM, Log() and LogLevel_Error. Include your base
 *     header first and #define CD32_HAS_PROJECT_TYPES; otherwise the
 *     fallbacks below are used. LogLevel_Error picks the log level.
 *
 * OWNERSHIP
 *   Nodes are heap objects handled through CdNode*. A node owns its
 *   children: CdNodeDestroy(root) frees the whole tree. Never destroy a
 *   child that is still attached to a parent, never attach one node to two
 *   parents, and don't copy a CdNode by value (the kids pointers would be
 *   shared).
 *
 * ============================================================================
 *  LAYER 1 -- THE FILE ON DISK  (binary)
 * ============================================================================
 *
 *   offset  size  field
 *   ------  ----  -----------------------------------------------------------
 *   0x0000  2     magic        "LZ"  (0x4C 0x5A)
 *   0x0002  ...   FastLZ level-2 compressed stream, runs to end of file.
 *
 *   There is NO uncompressed-size field, NO checksum and NO trailer.  The
 *   stream simply ends at EOF (the decoder stops when the input is used up).
 *   For this file: 451,142 bytes on disk -> 7,098,733 bytes decompressed,
 *   156,496 tokens (11,229 literal runs, 145,267 back-references).
 *
 *   FastLZ level-2 token stream (little-endian, byte oriented):
 *
 *   First byte: ctrl0.  Its top 3 bits are the FastLZ *level marker*
 *   (001b = level 2), NOT a match.  Low 5 bits = literal count - 1.
 *   In this file ctrl0 = 0x32 ('2') -> 19 literal bytes "TreeFile {\r\n C3Data".
 *   (That is why the file appears to start with the text "LZ2TreeFile".)
 *
 *   Every following token starts with a control byte `c`:
 *
 *     c < 0x20  LITERAL RUN
 *               u8  c                 ; run length - 1  (1..32 bytes)
 *               u8  bytes[c + 1]      ; copied verbatim to output
 *
 *     c >= 0x20 BACK-REFERENCE (match)
 *               u8  c                 ; bits 7..5 = L, bits 4..0 = distance high
 *               if (L == 7)           ; long match: extra length bytes
 *                   u8 ext[]          ; 0xFF,0xFF,...,last (<0xFF); all summed
 *               u8  dist_lo
 *               if ((c & 0x1F) == 0x1F && dist_lo == 0xFF)   ; "far" match
 *                   u16be dist_far
 *
 *               match length = L + 2 + sum(ext)              ( >= 3 )
 *               distance     = ((c & 0x1F) << 8) + dist_lo + 1   (1..8191)
 *                            = dist_far + 8192                (8192..73727)
 *               copy `length` bytes from (output_pos - distance); the source
 *               may overlap the destination (byte-by-byte copy).
 *
 * ============================================================================
 *  LAYER 2 -- THE DECOMPRESSED PAYLOAD  (text "TreeFile")
 * ============================================================================
 *
 *   Pure ASCII/ANSI text, CRLF line endings, no tabs.  Indentation is ONE
 *   space per nesting level (max depth 17 in this file).  Every line is one of:
 *
 *     <Name> {          open an object   (Name may be empty: "{" = anonymous
 *                                         list element)
 *     <Name> [          open a list/collection
 *     }   or   ]        close -- written ONE level deeper than its opener
 *     <Key> = <value>   property.  Keys are space-padded so '=' lines up.
 *     . = <value>       continuation of the previous property's value
 *
 *   Properties and child nodes are interleaved; their order is kept.
 *
 *   Value encodings (observed):
 *     decimal      Version   = 3200        unsigned; 4294967295 == (DWORD)-1
 *     list         Size      = 1280,800    points / rects: "l,t,r,b"; items
 *                  RealRect  = 602.35,...  may be decimals (kept as text)
 *     string       Name      = "PLC1"      NO escaping. The first and last '"'
 *                                          are delimiters; inner quotes are
 *                                          literal. Longer than 80 chars: 80
 *                                          per line, rest in `. = "..."` lines.
 *     GUID         Guid      = {0CBE3840-F5D6-4EA6-805C-5D6354F8B7B3}
 *     blob         Source    = 0x22        LOWER-case hex = byte COUNT
 *                  .         = 0xC3F3...   UPPER-case hex = data, up to 40
 *                                          bytes (80 hex chars) per line.
 *                                          An empty blob is "0x0" + ". = 0x".
 *
 *   Key padding width: Crimson pads to a width taken from class metadata
 *   (including properties it did not write, and repeated keys can differ
 *   from the rest of the node), so it cannot be rebuilt from the keys alone.
 *   The parser stores each property's width in CdValue.padWidth; new
 *   properties use CdNode.keyWidth (the node's first width) -> byte-exact
 *   round trip for unedited trees.
 *
 *   Special keys:
 *     *      = "ClassName"   runtime class of the object when it differs from
 *                            the default for that slot (e.g. "CodedItem")
 *     Fixed  = n             persistent object ID (unique per object)
 *     NDX    = n             index of the element inside its parent list
 *     Handle = n             runtime handle (pages, comms, ...)
 *   Keys can repeat (device "Config" holds repeating TagName/TagSlot/
 *   TagType/TagAddr groups), so parse properties as an ordered multimap.
 *
 *   Top-level layout of this file:
 *     TreeFile {
 *      C3Data {                       -> struct CdC3DataHeader
 *       System {   * = "GenericSystemItem"
 *        Comms     ports, devices, device tag maps (EIP2aMaster -> PLC1)
 *        Tags      HMI tag database (TagFlag / TagNumeric / TagString ...)
 *        Persist   Programs   Web   Log   Secure   Lang   Color
 *        Control   Sql        DevCon
 *        UI        Pages [DispPage...], Images {Files [...]}  (~96% of bytes;
 *                  embedded images are EMF/JPEG blobs under Images.Files)
 *
 * ============================================================================
 *  LAYER 3 -- BINARY BLOBS INSIDE THE TEXT
 * ============================================================================
 *   CodedItem.Source : tokenised expression source (see CodedSource below)
 *   CodedItem.Object : compiled bytecode for the Crimson runtime (opaque).
 *                      Observed: always begins with a 4-byte header, e.g.
 *                      41 04 00 00 / 43 04 00 00 / 81 04 00 00, and ends
 *                      with 0x80 (3,133 items) or 0x8D (54 items).
 *                      If you change a Source, its Object is stale; leave
 *                      C3Data.Recomp = 1 so Crimson rebuilds it.
 *   Images.Files[].Data : raw image file bytes (EMF " EMF" sig, JPEG, ...)
 *   Programs ... List    : packed u16 arrays
 */
#pragma once
#include <cassert>
#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>


/* ----------------------------------------------------------------------- */
/*  Layer 1: on-disk binary structures                                      */
/* ----------------------------------------------------------------------- */
#pragma pack(push, 1)

struct CdFileHeader                   // @ 0x0000
{
    i8 magic[2];                        // "LZ"
    u8 ctrl0;                           // (1 << 5) | (literal_count - 1); level 2
    // u8 first_literals[(ctrl0 & 0x1F) + 1];
    // tokens ... until EOF
};

struct CdFlzLiteralRun                // ctrl < 0x20
{
    u8 ctrl;                            // count - 1
    // u8 data[ctrl + 1];
};

struct CdFlzShortMatch                // 0x20 <= ctrl < 0xE0   (len 3..8)
{
    u8 ctrl;                            // [7:5] = len-2, [4:0] = (dist-1) >> 8
    u8 dist_lo;
    // if ((ctrl & 0x1F) == 0x1F && dist_lo == 0xFF) u16be dist_far;
};

struct CdFlzLongMatch                 // ctrl >= 0xE0          (len >= 9)
{
    u8 ctrl;                            // [7:5] = 7,     [4:0] = (dist-1) >> 8
    // u8 len_ext[n];                   // 0xFF ... 0xFF, last < 0xFF
    // u8 dist_lo;
    // if ((ctrl & 0x1F) == 0x1F && dist_lo == 0xFF) u16be dist_far;
};

#pragma pack(pop)

#define CD32_MAX_L2_DISTANCE   8191u              // near-distance limit
#define CD32_MAX_FAR_DISTANCE  (65535u + 8192u)   // 73727
#define CD32_MAX_LITERAL_RUN   32u

/* Decompress a whole .cd32 image ("LZ" + stream) into *out. */
inline bool CdDecompress(const void* data, u64 n, std::string* out)
{
    VALIDATE_V(data && out, false);
    const u8* src = (const u8*)data;
    VALIDATE_VM(n >= 3 && src[0] == 'L' && src[1] == 'Z', false, LogLevel_Error,
                "cd32: bad magic (expected \"LZ\")");
    VALIDATE_VM((src[2] >> 5) == 1, false, LogLevel_Error, "cd32: not a FastLZ level-2 stream");
 
    out->clear();
    out->reserve(n * 16);
    u64 ip   = 2;
    u32 ctrl = src[ip++] & 31;
 
    for (;;)
    {
        if (ctrl >= 32)                                     // back-reference
        {
            u32 len = (ctrl >> 5) - 1;
            u32 ofs = (ctrl & 31) << 8;
            if (len == 6)
            {
                u32 code;
                do
                {
                    VALIDATE_VM(ip < n, false, LogLevel_Error, "cd32: truncated stream");
                    code = src[ip++];
                    len += code;
                } while (code == 255);
            }
            VALIDATE_VM(ip < n, false, LogLevel_Error, "cd32: truncated stream");
            u32 code = src[ip++];
            u64 dist = (u64)ofs + code + 1;
            if (code == 255 && ofs == (31u << 8))           // far match
            {
                VALIDATE_VM(ip + 2 <= n, false, LogLevel_Error, "cd32: truncated stream");
                dist = (((u64)src[ip] << 8) | src[ip + 1]) + CD32_MAX_L2_DISTANCE + 1;
                ip += 2;
            }
            len += 3;
            VALIDATE_VM(dist <= out->size(), false, LogLevel_Error,
                        "cd32: bad match distance at input offset 0x%llx", (unsigned long long)ip);
            u64 ref = out->size() - dist;
            for (u32 i = 0; i < len; ++i)
            {
                out->push_back((*out)[ref + i]);
            }
        }
        else                                                // literal run
        {
            u32 cnt = ctrl + 1;
            VALIDATE_VM(ip + cnt <= n, false, LogLevel_Error, "cd32: truncated stream");
            out->append((const char*)(src + ip), cnt);
            ip += cnt;
        }
        if (ip >= n)
        {
            break;
        }
        ctrl = src[ip++];
    }
    return true;
}

/* Compress n bytes into a complete .cd32 image ("LZ" + FastLZ level-2
   stream) in *out. Any FastLZ level-2 decoder can read it. The bytes differ
   from Crimson's own output (FastLZ allows many valid encodings) but decode
   to the same text. chainDepth trades speed for size (8..256 is sensible). */
inline bool CdCompress(const u8* in, u64 n, std::vector<u8>* out, i32 chainDepth = 32)
{
    VALIDATE_V(in && out, false);
    VALIDATE_VM(n > 0, false, LogLevel_Error, "cd32: nothing to compress");

    out->clear();
    out->reserve(n / 8 + 64);
    out->push_back('L');
    out->push_back('Z');
    bool first = true;                       // first token carries level bit

    u64 litStart = 0;
    u64 litLen   = 0;
    auto flushLiterals = [&]()
    {
        while (litLen)
        {
            u64 cnt  = litLen < CD32_MAX_LITERAL_RUN ? litLen : CD32_MAX_LITERAL_RUN;
            u8  ctrl = (u8)(cnt - 1);
            if (first)
            {
                ctrl |= 0x20;
                first = false;
            }
            out->push_back(ctrl);
            out->insert(out->end(), in + litStart, in + litStart + cnt);
            litStart += cnt;
            litLen   -= cnt;
        }
    };
    auto emitLenExt = [&](u64 e)
    {
        while (e >= 255)
        {
            out->push_back(255);
            e -= 255;
        }
        out->push_back((u8)e);
    };

    const u32 hashBits = 16;
    const u32 none     = 0xFFFFFFFFu;
    std::vector<u32> head((u64)1 << hashBits, none);
    std::vector<u32> prev(n, none);
    auto hash3 = [&](u64 p) -> u32
    {
        u32 v = (u32)in[p] | ((u32)in[p + 1] << 8) | ((u32)in[p + 2] << 16);
        return (v * 2654435761u) >> (32 - hashBits);
    };
    auto insert = [&](u64 p)
    {
        if (p + 3 > n)
        {
            return;
        }
        u32 h   = hash3(p);
        prev[p] = head[h];
        head[h] = (u32)p;
    };

    u64 i = 0;
    while (i < n)
    {
        u64 bestLen  = 0;
        u64 bestDist = 0;
        if (i > 0 && i + 3 <= n)
        {
            u32 cand  = head[hash3(i)];
            i32 depth = chainDepth;
            while (cand != none && depth-- > 0)
            {
                u64 dist = i - cand;
                if (dist > CD32_MAX_FAR_DISTANCE)
                {
                    break;                                  // chain only gets older
                }
                u64 len    = 0;
                u64 maxLen = n - i;
                while (len < maxLen && in[cand + len] == in[i + len])
                {
                    ++len;
                }
                u64 minLen = dist > CD32_MAX_L2_DISTANCE ? 5 : 3;   // far costs 4+ bytes
                if (len >= minLen && len > bestLen)
                {
                    bestLen  = len;
                    bestDist = dist;
                    if (len >= 4096)
                    {
                        break;                              // good enough
                    }
                }
                cand = prev[cand];
            }
        }

        if (bestLen == 0)
        {
            if (litLen == 0)
            {
                litStart = i;
            }
            ++litLen;
            insert(i);
            ++i;
            continue;
        }

        flushLiterals();
        VALIDATE_V(!first, false);                          // first token must be literal

        if (bestDist <= CD32_MAX_L2_DISTANCE)
        {
            u32 d = (u32)(bestDist - 1);                    // 0..8190
            if (bestLen <= 8)
            {
                out->push_back((u8)(((bestLen - 2) << 5) | (d >> 8)));
            }
            else
            {
                out->push_back((u8)((7u << 5) | (d >> 8)));
                emitLenExt(bestLen - 9);
            }
            out->push_back((u8)(d & 255));
        }
        else
        {
            u32 f = (u32)(bestDist - (CD32_MAX_L2_DISTANCE + 1));   // 0..65535
            if (bestLen <= 8)
            {
                out->push_back((u8)(((bestLen - 2) << 5) | 31));
            }
            else
            {
                out->push_back((u8)((7u << 5) | 31));
                emitLenExt(bestLen - 9);
            }
            out->push_back(255);
            out->push_back((u8)(f >> 8));
            out->push_back((u8)(f & 255));
        }
        for (u64 k = 0; k < bestLen; ++k)
        {
            insert(i + k);
        }
        i += bestLen;
    }
    flushLiterals();
    return true;
}

inline bool CdCompressText(const std::string& text, std::vector<u8>* out, i32 chainDepth = 32)
{
    return CdCompress((const u8*)text.data(), text.size(), out, chainDepth);
}

/* ----------------------------------------------------------------------- */
/*  Layer 2: generic text-tree model                                        */
/* ----------------------------------------------------------------------- */
enum CdValueKind
{
    CdValueKind_Int,
    CdValueKind_List,
    CdValueKind_String,
    CdValueKind_Blob,
    CdValueKind_Guid,
    CdValueKind_Raw,
};

struct CdValue
{
    CdValueKind            kind     = CdValueKind_Raw;
    u64                      u        = 0;   // Int (Blob: byte count as parsed)
    std::vector<std::string> list;           // List items as written ("640", "602.35")
    std::string              str;            // String / Guid / Raw text
    std::vector<u8>          blob;           // Blob bytes
    u64                      padWidth = 0;   // '=' column as read (0 = node default)
};

struct CdProp
{
    std::string key;
    CdValue   value;
};

struct CdNodeSlot                          // file order of props / kids
{
    bool isNode;
    u32  index;
};

struct CdNode
{
    std::string               name;          // "" for anonymous "{"
    i8                        open = '{';    // '{' object, '[' list
    std::vector<CdProp>     props;         // ordered, keys may repeat
    std::vector<CdNode*>    kids;          // owned
    std::vector<CdNodeSlot> order;         // interleaving of props / kids
    u64                       keyWidth = 0;  // default '=' column
};

/* ---- values ------------------------------------------------------------ */
inline CdValue CdValueMakeInt(u64 v)
{
    CdValue r;
    r.kind = CdValueKind_Int;
    r.u    = v;
    return r;
}

inline CdValue CdValueMakeStr(const std::string& s)
{
    CdValue r;
    r.kind = CdValueKind_String;
    r.str  = s;
    return r;
}

inline CdValue CdValueMakeGuid(const std::string& g)
{
    CdValue r;
    r.kind = CdValueKind_Guid;
    r.str  = g;
    return r;
}

inline CdValue CdValueMakeBlob(const std::vector<u8>& b)
{
    CdValue r;
    r.kind = CdValueKind_Blob;
    r.u    = b.size();
    r.blob = b;
    return r;
}

inline CdValue CdValueMakeList(const std::vector<i64>& v)
{
    CdValue r;
    r.kind = CdValueKind_List;
    for (i64 x : v)
    {
        r.list.push_back(std::to_string(x));
    }
    return r;
}

/* Parse decimal text ("-12", "640"). Returns false if not an integer. */
inline bool CdParseI64(const std::string& s, i64* out)
{
    VALIDATE_V(out, false);
    u64  i   = 0;
    bool neg = false;
    if (i < s.size() && s[i] == '-')
    {
        neg = true;
        ++i;
    }
    if (i >= s.size())
    {
        return false;
    }
    u64 v = 0;
    for (; i < s.size(); ++i)
    {
        i8 c = (i8)s[i];
        if (c < '0' || c > '9')
        {
            return false;
        }
        v = v * 10 + (u64)(c - '0');
    }
    *out = neg ? -(i64)v : (i64)v;
    return true;
}

inline i64 CdValueListInt(const CdValue* v, u64 i)
{
    VALIDATE_V(v && i < v->list.size(), 0);
    i64 r = 0;
    if (!CdParseI64(v->list[i], &r))
    {
        r = (i64)strtod(v->list[i].c_str(), nullptr);    // decimal item: truncate
    }
    return r;
}

inline double CdValueListNum(const CdValue* v, u64 i)
{
    VALIDATE_V(v && i < v->list.size(), 0.0);
    return strtod(v->list[i].c_str(), nullptr);
}

/* ---- nodes ------------------------------------------------------------- */
inline CdNode* CdNodeCreate(const std::string& name, i8 open = '{')
{
    CdNode* n = new CdNode;
    n->name = name;
    n->open = open;
    return n;
}

/* Frees the node and all of its children. */
inline void CdNodeDestroy(CdNode* n)
{
    if (!n)
    {
        return;
    }
    for (CdNode* k : n->kids)
    {
        CdNodeDestroy(k);
    }
    delete n;
}

inline CdValue* CdNodeGetProp(CdNode* n, const std::string& key)
{
    VALIDATE_V(n, nullptr);
    for (CdProp& p : n->props)
    {
        if (p.key == key)
        {
            return &p.value;
        }
    }
    return nullptr;
}

inline const CdValue* CdNodeGetProp(const CdNode* n, const std::string& key)
{
    VALIDATE_V(n, nullptr);
    for (const CdProp& p : n->props)
    {
        if (p.key == key)
        {
            return &p.value;
        }
    }
    return nullptr;
}

inline u64 CdNodeGetInt(const CdNode* n, const std::string& key, u64 def = 0)
{
    const CdValue* v = CdNodeGetProp(n, key);
    return v ? v->u : def;
}

inline std::string CdNodeGetStr(const CdNode* n, const std::string& key)
{
    const CdValue* v = CdNodeGetProp(n, key);
    return v ? v->str : std::string();
}

/* Value of the "*" key ("" = default class for that slot). */
inline std::string CdNodeGetClass(const CdNode* n)
{
    return CdNodeGetStr(n, "*");
}

inline CdNode* CdNodeGetChild(const CdNode* n, const std::string& name)
{
    VALIDATE_V(n, nullptr);
    for (CdNode* c : n->kids)
    {
        if (c->name == name)
        {
            return c;
        }
    }
    return nullptr;
}

/* Depth-first search for the first node with this name (and class, if
   cls is not empty). Includes n itself.                                  */
inline CdNode* CdNodeFind(CdNode* n, const std::string& name, const std::string& cls = "")
{
    VALIDATE_V(n, nullptr);
    if (n->name == name && (cls.empty() || CdNodeGetClass(n) == cls))
    {
        return n;
    }
    for (CdNode* k : n->kids)
    {
        CdNode* r = CdNodeFind(k, name, cls);
        if (r)
        {
            return r;
        }
    }
    return nullptr;
}

/* Append a property (keeps file order). Returns the stored value. */
inline CdValue* CdNodeAddProp(CdNode* n, const std::string& key, const CdValue& v)
{
    VALIDATE_V(n, nullptr);
    CdProp p;
    p.key   = key;
    p.value = v;
    n->props.push_back(p);
    n->order.push_back({ false, (u32)(n->props.size() - 1) });
    return &n->props.back().value;
}

/* Append a child; n takes ownership. Returns child. */
inline CdNode* CdNodeAddChild(CdNode* n, CdNode* child)
{
    VALIDATE_V(n && child && child != n, nullptr);
    n->kids.push_back(child);
    n->order.push_back({ true, (u32)(n->kids.size() - 1) });
    return child;
}

inline CdNode* CdNodeAddChildNew(CdNode* n, const std::string& name, i8 open = '{')
{
    VALIDATE_V(n, nullptr);
    return CdNodeAddChild(n, CdNodeCreate(name, open));
}

/* Change the first property with this key (keeping its layout), or
   append it.                                                             */
inline CdValue* CdNodeSetProp(CdNode* n, const std::string& key, const CdValue& v)
{
    VALIDATE_V(n, nullptr);
    CdValue* p = CdNodeGetProp(n, key);
    if (p)
    {
        u64 w = p->padWidth;
        *p = v;
        p->padWidth = w;
        return p;
    }
    return CdNodeAddProp(n, key, v);
}

inline CdValue* CdNodeSetInt(CdNode* n, const std::string& key, u64 v)
{
    return CdNodeSetProp(n, key, CdValueMakeInt(v));
}

inline CdValue* CdNodeSetStr(CdNode* n, const std::string& key, const std::string& s)
{
    return CdNodeSetProp(n, key, CdValueMakeStr(s));
}

/* Detach child i and return it (caller now owns it). */
inline CdNode* CdNodeDetachChild(CdNode* n, u64 i)
{
    VALIDATE_V(n && i < n->kids.size(), nullptr);
    CdNode* c = n->kids[i];
    n->kids.erase(n->kids.begin() + i);
    for (u64 s = 0; s < n->order.size(); )
    {
        if (n->order[s].isNode && n->order[s].index == i)
        {
            n->order.erase(n->order.begin() + s);
            continue;
        }
        if (n->order[s].isNode && n->order[s].index > i)
        {
            --n->order[s].index;
        }
        ++s;
    }
    return c;
}

inline bool CdNodeRemoveChild(CdNode* n, u64 i)
{
    CdNode* c = CdNodeDetachChild(n, i);
    if (!c)
    {
        return false;
    }
    CdNodeDestroy(c);
    return true;
}

inline bool CdNodeRemoveProp(CdNode* n, u64 i)
{
    VALIDATE_V(n && i < n->props.size(), false);
    n->props.erase(n->props.begin() + i);
    for (u64 s = 0; s < n->order.size(); )
    {
        if (!n->order[s].isNode && n->order[s].index == i)
        {
            n->order.erase(n->order.begin() + s);
            continue;
        }
        if (!n->order[s].isNode && n->order[s].index > i)
        {
            --n->order[s].index;
        }
        ++s;
    }
    return true;
}

/* ---- parser ------------------------------------------------------------ */
inline i32 CdHexDigit(i8 c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

/* "0xC3F3..." -> appended bytes. */
inline bool CdAppendHexBytes(std::vector<u8>* b, const std::string& s)
{
    VALIDATE_V(b && s.size() >= 2 && s[0] == '0' && s[1] == 'x', false);
    VALIDATE_V((s.size() & 1) == 0, false);
    for (u64 i = 2; i + 1 < s.size(); i += 2)
    {
        i32 hi = CdHexDigit((i8)s[i]);
        i32 lo = CdHexDigit((i8)s[i + 1]);
        VALIDATE_V(hi >= 0 && lo >= 0, false);
        b->push_back((u8)((hi << 4) | lo));
    }
    return true;
}

inline bool CdParseValue(const std::string& v, CdValue* r)
{
    VALIDATE_V(r, false);
    *r = CdValue();
    if (!v.empty() && v[0] == '"')
    {
        r->kind = CdValueKind_String;
        r->str  = v.size() >= 2 ? v.substr(1, v.size() - 2) : std::string();
        return true;
    }
    if (v.size() > 2 && v[0] == '0' && v[1] == 'x')
    {
        r->kind = CdValueKind_Blob;
        u64 count = 0;
        for (u64 i = 2; i < v.size(); ++i)
        {
            i32 d = CdHexDigit((i8)v[i]);
            VALIDATE_V(d >= 0, false);
            count = (count << 4) | (u64)d;
        }
        r->u = count;                                       // declared byte count
        return true;
    }
    if (!v.empty() && v[0] == '{')
    {
        r->kind = CdValueKind_Guid;
        r->str  = v;
        return true;
    }
    if (v.find(',') != std::string::npos)
    {
        r->kind = CdValueKind_List;
        u64 p = 0;
        for (;;)
        {
            u64 q = v.find(',', p);
            r->list.push_back(v.substr(p, q == std::string::npos ? std::string::npos : q - p));
            if (q == std::string::npos)
            {
                break;
            }
            p = q + 1;
        }
        return true;
    }
    i64 iv = 0;
    if (CdParseI64(v, &iv))
    {
        r->kind = CdValueKind_Int;
        r->u    = (u64)iv;
        return true;
    }
    r->kind = CdValueKind_Raw;
    r->str  = v;
    return true;
}

/* Parse the decompressed TreeFile text. On success *outRoot is the root
   ("TreeFile"), owned by the caller: CdNodeDestroy(root).              */
inline CdNode* CdTreeParse(const std::string& text)
{
    std::vector<CdNode*> stack;
    CdNode*  root = nullptr;
    CdValue* last = nullptr;                              // for ". =" continuations
    u64        pos  = 0;
    u64        lineNo = 0;

#define CD_FAIL(_msg, _line)                                                            \
LOG(LogLevel_Error, "cd32: line %llu: %s: %s", (unsigned long long)lineNo, _msg, _line);\
FAIL;                                                                                   \
CdNodeDestroy(root);                                                                    \
return nullptr

    //auto fail = [&](const std::string& msg, const std::string& line) -> bool
    //{
    //    Log(__FILENAME__, __LINE__, LogLevel_Error, "cd32: line %llu: %s: %s",
    //        (unsigned long long)lineNo, msg.c_str(), line.c_str());
    //    FAIL;
    //    CdNodeDestroy(root);
    //    return false;
    //};

    while (pos < text.size())
    {
        u64 eol = text.find('\n', pos);
        if (eol == std::string::npos)
        {
            eol = text.size();
        }
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        ++lineNo;
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }

        u64 ind = line.find_first_not_of(' ');
        if (ind == std::string::npos)
        {
            continue;
        }
        std::string s = line.substr(ind);

        if (s == "}" || s == "]")
        {
            if (stack.empty())
            {
                CD_FAIL("unbalanced close", s.c_str());
            }
            stack.pop_back();
            last = nullptr;
            continue;
        }

        u64 eq = s.find(" = ");
        if (eq == std::string::npos && (s.back() == '{' || s.back() == '['))
        {
            CdNode* n = CdNodeCreate(s.size() > 1 ? s.substr(0, s.size() - 2) : std::string(),
                                         (i8)s.back());
            if (stack.empty())
            {
                if (root)
                {
                    CdNodeDestroy(n);
                    CD_FAIL("more than one root node", s.c_str());
                }
                root = n;
            }
            else
            {
                CdNodeAddChild(stack.back(), n);
            }
            stack.push_back(n);
            last = nullptr;
            continue;
        }
        if (eq == std::string::npos || stack.empty())
        {
            CD_FAIL("unparseable line", s.c_str());
        }

        std::string key = s.substr(0, s.find(' '));
        std::string val = s.substr(eq + 3);

        if (key == ".")                                     // continuation
        {
            if (!last)
            {
                CD_FAIL("continuation without a value", s.c_str());
            }
            if (last->kind == CdValueKind_Blob)
            {
                if (!CdAppendHexBytes(&last->blob, val))
                {
                    CD_FAIL("bad hex data", s.c_str());
                }
            }
            else if (last->kind == CdValueKind_String && val.size() >= 2)
            {
                last->str += val.substr(1, val.size() - 2);
            }
            continue;
        }

        CdNode* cur = stack.back();
        if (cur->props.empty())
        {
            cur->keyWidth = eq;                             // node's default '=' column
        }
        CdValue v;
        if (!CdParseValue(val, &v))
        {
            CD_FAIL("bad value", s.c_str());
        }
        v.padWidth = eq;
        last = CdNodeAddProp(cur, key, v);
    }

    if (!root)
    {
        CD_FAIL("empty tree", "");
    }
    if (!stack.empty())
    {
        CD_FAIL("missing close bracket at end of file", root->name.c_str());
    }
    return root;
}

/* ---- writer: node tree -> TreeFile text (Crimson's exact layout) ------- */
inline void CdAppendHexU64(std::string* o, u64 v)        // lower-case, no padding
{
    static const i8 digits[] = { '0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f' };
    i8  buf[16];
    i32 n = 0;
    do
    {
        buf[n++] = digits[v & 15];
        v >>= 4;
    } while (v);
    while (n)
    {
        o->push_back((char)buf[--n]);
    }
}

inline void CdWriteValueLines(std::string* o, const std::string& key, const CdValue& v,
                                u64 width, u64 indent)
{
    static const i8 hexUpper[] = { '0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F' };
    if (v.padWidth)
    {
        width = v.padWidth;
    }
    auto head = [&](const std::string& k)
    {
        o->append(indent, ' ');
        o->append(k);
        o->append(width > k.size() ? width - k.size() : 0, ' ');
        o->append(" = ");
    };

    switch (v.kind)
    {
        case CdValueKind_Int:
        {
            head(key);
            i64 s = (i64)v.u;
            o->append(s < 0 ? std::to_string(s) : std::to_string(v.u));
            o->append("\r\n");
        } break;

        case CdValueKind_List:
        {
            head(key);
            for (u64 i = 0; i < v.list.size(); ++i)
            {
                if (i)
                {
                    o->push_back(',');
                }
                o->append(v.list[i]);
            }
            o->append("\r\n");
        } break;

        case CdValueKind_String:                          // 80 chars per line
        {
            const u64 chunk = 80;
            u64 p = 0;
            head(key);
            do
            {
                if (p)
                {
                    head(".");
                }
                o->push_back('"');
                o->append(v.str.substr(p, chunk));
                o->append("\"\r\n");
                p += chunk;
            } while (p < v.str.size());
        } break;

        case CdValueKind_Blob:                            // 40 bytes per line
        {
            head(key);
            o->append("0x");
            CdAppendHexU64(o, v.blob.size());
            o->append("\r\n");
            u64 p = 0;
            do                                              // empty blob -> ". = 0x"
            {
                head(".");
                o->append("0x");
                for (u64 k = p; k < v.blob.size() && k < p + 40; ++k)
                {
                    o->push_back((char)hexUpper[v.blob[k] >> 4]);
                    o->push_back((char)hexUpper[v.blob[k] & 15]);
                }
                o->append("\r\n");
                p += 40;
            } while (p < v.blob.size());
        } break;

        case CdValueKind_Guid:
        case CdValueKind_Raw:
        {
            head(key);
            o->append(v.str);
            o->append("\r\n");
        } break;
    }
}

inline void CdWriteNode(std::string* o, const CdNode* n, u64 depth)
{
    o->append(depth, ' ');
    if (!n->name.empty())
    {
        o->append(n->name);
        o->push_back(' ');
    }
    o->push_back((char)n->open);
    o->append("\r\n");

    u64 width = n->keyWidth;                                // default for new props
    if (!width)
    {
        for (const CdProp& p : n->props)
        {
            if (p.key.size() > width)
            {
                width = p.key.size();
            }
        }
    }

    std::vector<bool> propDone(n->props.size());
    std::vector<bool> kidDone(n->kids.size());
    for (const CdNodeSlot& s : n->order)
    {
        if (s.isNode && s.index < n->kids.size() && !kidDone[s.index])
        {
            CdWriteNode(o, n->kids[s.index], depth + 1);
            kidDone[s.index] = true;
        }
        else if (!s.isNode && s.index < n->props.size() && !propDone[s.index])
        {
            CdWriteValueLines(o, n->props[s.index].key, n->props[s.index].value, width, depth + 1);
            propDone[s.index] = true;
        }
    }
    // anything pushed straight into props / kids without CdNodeAdd*
    for (u64 i = 0; i < n->props.size(); ++i)
    {
        if (!propDone[i])
        {
            CdWriteValueLines(o, n->props[i].key, n->props[i].value, width, depth + 1);
        }
    }
    for (u64 i = 0; i < n->kids.size(); ++i)
    {
        if (!kidDone[i])
        {
            CdWriteNode(o, n->kids[i], depth + 1);
        }
    }

    o->append(depth + 1, ' ');
    o->push_back(n->open == '[' ? ']' : '}');
    o->append("\r\n");
}

/* Node tree -> TreeFile text. Byte-identical to the input for an unedited
   tree from CdTreeParse().                                              */
inline bool CdTreeSerialize(const CdNode* root, std::string* out)
{
    VALIDATE_V(root && out, false);
    out->clear();
    out->reserve(1 << 20);
    CdWriteNode(out, root, 0);
    return true;
}

/* Read + decompress + parse. Caller owns *outRoot (CdNodeDestroy). */
inline CdNode* CdLoad(const std::string& path)
{
    std::string raw;
    if (!FileRead(path.c_str(), raw))
        return nullptr;

    std::string text;
    if (!CdDecompress(raw.c_str(), raw.size() - 1, &text))
        return nullptr;

    return CdTreeParse(text);
}

/* Serialize + compress + "LZ" header, in memory. */
inline bool CdBuild(const CdNode* root, std::vector<u8>* out, i32 chainDepth = 32)
{
    std::string text;
    if (!CdTreeSerialize(root, &text))
    {
        return false;
    }
    return CdCompressText(text, out, chainDepth);
}

/* Serialize + compress + write. */
inline bool CdSave(const CdNode* root, const std::string& path, i32 chainDepth = 32)
{
    std::vector<u8> image;
    if (!CdBuild(root, &image, chainDepth))
    {
        return false;
    }
    return FileWrite(path.c_str(), CreateArrayView(image));
}

/* ----------------------------------------------------------------------- */
/*  Layer 2: typed records (what the important objects contain)             */
/*  Logical C structs -- fill them from CdNode props.                     */
/* ----------------------------------------------------------------------- */

/* TreeFile.C3Data (properties) */
struct CdC3DataHeader
{
    std::string guid;            // Guid    {0CBE3840-F5D6-4EA6-805C-5D6354F8B7B3}
    u32         version;         // Version 3200   (Crimson 3.2)
    std::string config;          // Config  "Red Lion Controls"
    std::string build;           // Build   "1056"
    u32         recomp;          // Recomp  1 = needs recompile
    u32         circle;          // Circle
    u32         pending;         // Pending
    u32         image;           // Image
    u32         locked;          // Locked
    std::string password;        // Password ""  (plain text when set)
    std::string email;           // Email
    std::string lastLinkOptions; // LastLinkOptions "FirstDownload"
};

/* C3Data.System */
struct CdSystemItem            // * = "GenericSystemItem"
{
    u32         fixed;           // Fixed  2
    u32         format;          // Format 4018  (database format version)
    u32         major;           // Major  2
    std::string lastAddr;        // LastAddr
    // children: Comms Tags Persist Programs Web Log Secure Lang Color
    //           Control Sql DevCon UI
};

/* 32-bit comms address used by device tag maps (TagAddr).
   Observed: TagAddr == (TagType << 28) | (0xF0 << 16) | TagSlot
   e.g. W6_24VDC_POWER_FAIL: slot 243, type 0  -> 0x00F000F3 = 15728883
        W6_PIT0170.Value   : slot 244, type 14 -> 0xE0F000F4 = 3773825268 */
union CdCommsAddress
{
    u32 raw;
    struct                       // LSB first (MSVC / GCC / Clang on x86/ARM)
    {
        u32 offset : 16;         // TagSlot
        u32 table  : 8;          // 0xF0 for named (tag-name) addressing
        u32 extra  : 4;          // 0
        u32 type   : 4;          // == TagType
    } f;
};
static_assert(sizeof(CdCommsAddress) == 4, "CdCommsAddress must be 32 bits");

/* TagType codes seen in the EIP2a (Logix) device map ("inferred" from the
   member names that use each code).                                       */
enum CdTagType
{
    CdTagType_Bool = 0,        // .Open_Cmd, .Manual, W6_24VDC_POWER_FAIL ...
    CdTagType_Int  = 9,        // .Alarm_Time, .Fail_Time       (inferred: INT)
    CdTagType_DInt = 12,       // .Mode, .State, .ACC          (inferred: DINT)
    CdTagType_Real = 14,       // .Value, .High_Alarm_SP ...   (inferred: REAL)
};

/* Comms.Ethernet.Ports[CommsPortNetwork].Devices[{...}] */
struct CdCommsDevice
{
    u32         ndx, fixed;
    std::string name;            // "PLC1"
    u32         number;          // 2
    u32         split, delay, transact, preempt, spanning;
    // Enable : CodedItem
    // Config : * = "EIP2aMasterDeviceOptions", then repeating tag map groups
};

/* One repeating group inside the device Config (keys repeat in order). */
struct CdDeviceTagMap
{
    std::string      tagName;    // TagName "W6_24VDC_POWER_FAIL"  (PLC tag path)
    u32              tagSlot;    // TagSlot 243
    u32              tagType;    // TagType 0   (see CdTagType)
    CdCommsAddress tagAddr;    // TagAddr 15728883
};

/* Any expression-valued property: * = "CodedItem" (or Value/Color1/... with
   that class implied). Also "CodedText" for text-valued expressions.      */
struct CdCodedItem
{
    u32             fixed;
    std::vector<u8> source;      // Source : tokenised source, see below
    std::vector<u8> object;      // Object : compiled bytecode (opaque)
    u32             reqType, reqFlags;   // requested type
    u32             actType, actFlags;   // actual type
    u32             refBits;     // RefBits
    u32             ref;         // Ref : (hi << 16) | lo of the comms ref,
                                 //       or page handle for page refs
};

/* CodedItem.Source byte stream ("observed", not a full token table).
   Plain ASCII text, NUL-terminated, with tokens >= 0x80 for keywords,
   operators and references:
     0xC3 0xF3 <u16 lo> <u16 hi> "PLC1.W6_FIT0101.Low_Alarm" 00 0xC4
         -> reference to a comms item; (hi<<16)|lo == Ref (all 173
            single-ref sources). hi is NOT reliably the device number.
     0xF2 <u16 handle> "PROCESSPMP" 00
         -> reference to a display page; handle == Ref
     0xCA "Complex Code\r\n" ...   -> start of a multi-line code block
     0xC1 / 0xC2                   -> '(' / ')'      (inferred)
     0x9E                          -> ','            (inferred)
     0xCB "<name>" 00              -> named item/program reference (inferred)
   Example constant: "0x4B00" 00                                          */
#pragma pack(push, 1)
struct CdSourceCommsRef        // as it appears inside Source
{
    u8  open;                    // 0xC3
    u8  kind;                    // 0xF3
    u16 lo;                      // LE
    u16 hi;                      // LE
    // i8 name[];  NUL-terminated
    // u8 close;   0xC4
};
struct CdSourcePageRef
{
    u8  kind;                    // 0xF2
    u16 handle;                  // LE  (DispPage Handle)
    // i8 name[];  NUL-terminated
};
#pragma pack(pop)

/* System.Tags.Tags[ ] element, e.g. TagFlag {  (12 in this file) */
struct CdTagFlag
{
    u32         ndx, fixed;
    std::string name;            // "FIT0101"
    std::string desc, cls;       // Desc / Class
    u32         circle;
    // Value  : CodedItem (source points at PLC1.<tag>)
    // Format : * = "DispFormatFlag"
    // Color  : * = "DispColorFlag" { On, Off }   (RGB565 colours)
    u32         priv, extent, rdMode, access, persist, formLock;
    u32         formType, colType, flagTreatAs, takeBit, manipulate;
    u32         atomic, hasSP;
    // Event1/Event2 { Mode, Label : CodedText, ... }
    // Sec { Access, Logging, LogToPort, Drive, Store, Private }
};

/* System.UI.Pages[ ] element */
struct CdDispPage
{
    u32         ndx, fixed, handle;
    std::string name;            // "PROCESMAIN"
    i32         size[2];         // Size = 1280,800
    // List [ PrimBevel / PrimGroup / PrimTextBox / PrimDataBox /
    //        PrimRubyTextBox / PrimSimpleImage / ... ]
    // each primitive: RealRect = l,t,r,b (may be decimals) plus CodedItem
    // colours/actions
};

/* System.UI.Images.Files[ ] element */
struct CdImageFile
{
    u32             ndx, fixed, used;
    std::string     file;        // "C:\Redlion\Tempe\logo tempe.jpg" or "SYM:62,..."
    u32             type;        // 3 = external file, 4 = symbol / embedded
    i32             min[2], max[2], nat[2];   // Min / Max / Nat sizes
    std::vector<u8> data;        // Data = 0xN + continuation (EMF etc.)
};

/* ----------------------------------------------------------------------- */
/*  Tag index + rename-everywhere                                           */
/* ----------------------------------------------------------------------- */
/*
   Where a PLC tag name lives in a .cd32 (observed -- searched every string
   and every blob in the file for all 129 tag names):

   1. The device tag map: any node with repeating TagName/TagSlot/TagType/
      TagAddr props, e.g. the EIP2a device  Devices[{ Name = "PLC1" ...
      Config { * = "EIP2aMasterDeviceOptions"; TagName = ...; ... } }].
      The device is the Config node's parent (its Name is the prefix).

   2. Every expression that uses the tag: a "Source" blob (CodedItem /
      CodedText / any Source = 0xN property, anywhere in the tree -- pages,
      primitives, tag Value/Format/Color/Event, comms Enable, programs ...)
      holding the token
          C3 F3 <u16 lo> <u16 hi> "PLC1.W6_FIT0101.Alarm_Reset" 00 C4

   Nothing else holds the name: compiled "Object" bytecode refers to the
   item by slot/index, so renaming only rewrites text and Object/Ref/
   TagSlot/TagAddr stay valid. The Source byte count ("0xN") is recomputed
   from the blob when the file is written.

   Usage:
       CdTagIndex ix;
       CdTagIndexBuild(root, &ix);
       for (const CdTag& t : ix.tags) ... CdTagFullName(&t),
                                            CdTagIndexRefsTo(&ix, &t) ...
       std::unordered_map<std::string, std::string> renames;
       renames["W6_FIT0101.Alarm_Reset"] = "W6_FIT0101.Alm_Reset";
       CdRenameReport rep;
       if (CdTagsRename(root, renames, &rep)) CdSave(root, "out.cd32");
       else ... rep.errors ...
*/

/* One entry of a device tag map. */
struct CdTag
{
    CdNode*        device   = nullptr; // node that owns the map ({ Name = "PLC1" })
    CdNode*        config   = nullptr; // node holding the TagName/... props
    u64              nameProp = 0;       // index into config->props of TagName
    std::string      deviceName;         // "PLC1"
    std::string      name;               // "W6_FIT0101.Alarm_Reset"
    u32              slot = 0;           // TagSlot
    u32              type = 0;           // TagType
    CdCommsAddress addr = {};          // TagAddr
};

/* One use of a tag inside an expression Source blob. */
struct CdTagRef
{
    CdNode*   owner      = nullptr;   // node with the Source prop (CodedItem ...)
    u64         sourceProp = 0;         // index into owner->props
    u64         offset     = 0;         // byte offset of the 0xC3 token in the blob
    u16         lo = 0;                 // (hi << 16) | lo == owner "Ref"
    u16         hi = 0;
    std::string fullName;               // "PLC1.W6_FIT0101.Alarm_Reset"
    std::string path;                   // readable location, e.g.
        // C3Data/System/UI/Pages/DispPage[PROCESMAIN]/List/PrimGroup/List/
        // PrimRubyDataBox/DataItem/Value
};

struct CdTagIndex
{
    std::vector<CdTag>                                    tags;
    std::vector<CdTagRef>                                 refs;
    std::unordered_map<std::string, std::vector<u64>>       refsByName;   // fullName -> refs[]
    std::vector<u64>                                        dangling;     // refs with no map entry
};

struct CdRenameReport
{
    u64                      tagsRenamed    = 0;
    u64                      refsUpdated    = 0;
    u64                      sourcesChanged = 0;
    std::vector<std::string> errors;     // non-empty -> NOTHING was changed
    std::vector<std::string> log;        // one line per change
};

inline std::string CdTagFullName(const CdTag* t)
{
    VALIDATE_V(t, std::string());
    return t->deviceName.empty() ? t->name : t->deviceName + "." + t->name;
}

/* Find by "PLC1.Name" first, then by bare "Name". nullptr if missing. */
inline const CdTag* CdTagIndexFind(const CdTagIndex* ix, const std::string& nameOrFull)
{
    VALIDATE_V(ix, nullptr);
    for (const CdTag& t : ix->tags)
    {
        if (CdTagFullName(&t) == nameOrFull)
        {
            return &t;
        }
    }
    for (const CdTag& t : ix->tags)
    {
        if (t.name == nameOrFull)
        {
            return &t;
        }
    }
    return nullptr;
}

inline std::vector<const CdTagRef*> CdTagIndexRefsTo(const CdTagIndex* ix, const CdTag* t)
{
    std::vector<const CdTagRef*> r;
    VALIDATE_V(ix && t, r);
    auto it = ix->refsByName.find(CdTagFullName(t));
    if (it != ix->refsByName.end())
    {
        for (u64 i : it->second)
        {
            r.push_back(&ix->refs[i]);
        }
    }
    return r;
}

struct CdSourceToken
{
    u64         at;                     // offset of 0xC3
    u64         len;                    // bytes from 0xC3 through 0xC4
    u16         lo;
    u16         hi;
    std::string name;
};

/* All comms-reference tokens in a Source blob. */
inline std::vector<CdSourceToken> CdSourceScanCommsRefs(const std::vector<u8>& b)
{
    std::vector<CdSourceToken> out;
    for (u64 i = 0; i + 8 <= b.size(); ++i)
    {
        if (b[i] != 0xC3 || b[i + 1] != 0xF3)
        {
            continue;
        }
        u64 p = i + 6;
        while (p < b.size() && b[p] >= 0x20 && b[p] < 0x7F)
        {
            ++p;
        }
        if (p == i + 6 || p + 1 >= b.size() || b[p] != 0x00 || b[p + 1] != 0xC4)
        {
            continue;
        }
        CdSourceToken t;
        t.at  = i;
        t.len = p + 2 - i;
        t.lo  = (u16)(b[i + 2] | (b[i + 3] << 8));
        t.hi  = (u16)(b[i + 4] | (b[i + 5] << 8));
        t.name.assign((const char*)&b[i + 6], p - (i + 6));
        out.push_back(t);
        i = p + 1;
    }
    return out;
}

inline void CdTagIndexWalk(CdNode* n, CdNode* parent, std::vector<std::string>* path,
                             CdTagIndex* ix)
{
    std::string label = n->name.empty() ? std::string("{}") : n->name;
    const CdValue* nm = CdNodeGetProp((const CdNode*)n, "Name");
    if (nm && nm->kind == CdValueKind_String && !nm->str.empty())
    {
        label += "[" + nm->str + "]";
    }
    path->push_back(label);

    // 1) device tag map groups
    CdTag* cur = nullptr;
    for (u64 i = 0; i < n->props.size(); ++i)
    {
        const std::string& k = n->props[i].key;
        const CdValue&   v = n->props[i].value;
        if (k == "TagName" && v.kind == CdValueKind_String)
        {
            CdTag e;
            e.device     = parent;
            e.config     = n;
            e.nameProp   = i;
            e.deviceName = parent ? CdNodeGetStr(parent, "Name") : std::string();
            e.name       = v.str;
            ix->tags.push_back(e);
            cur = &ix->tags.back();
        }
        else if (cur && k == "TagSlot")
        {
            cur->slot = (u32)v.u;
        }
        else if (cur && k == "TagType")
        {
            cur->type = (u32)v.u;
        }
        else if (cur && k == "TagAddr")
        {
            cur->addr.raw = (u32)v.u;
        }
    }

    // 2) references inside expression sources
    for (u64 i = 0; i < n->props.size(); ++i)
    {
        if (n->props[i].key != "Source" || n->props[i].value.kind != CdValueKind_Blob)
        {
            continue;
        }
        for (const CdSourceToken& t : CdSourceScanCommsRefs(n->props[i].value.blob))
        {
            CdTagRef r;
            r.owner      = n;
            r.sourceProp = i;
            r.offset     = t.at;
            r.lo         = t.lo;
            r.hi         = t.hi;
            r.fullName   = t.name;
            for (u64 p = 1; p < path->size(); ++p)          // skip "TreeFile"
            {
                if (p > 1)
                {
                    r.path.push_back('/');
                }
                r.path += (*path)[p];
            }
            ix->refs.push_back(r);
        }
    }

    for (CdNode* k : n->kids)
    {
        CdTagIndexWalk(k, n, path, ix);
    }
    path->pop_back();
}

/* Build the tag list and every reference to every tag. Pointers in the
   index stay valid until the tree is edited structurally (Add/Remove).   */
inline bool CdTagIndexBuild(CdNode* root, CdTagIndex* ix)
{
    VALIDATE_V(root && ix, false);
    *ix = CdTagIndex();
    std::vector<std::string> path;
    CdTagIndexWalk(root, nullptr, &path, ix);

    std::unordered_map<std::string, bool> known;
    for (const CdTag& t : ix->tags)
    {
        known[CdTagFullName(&t)] = true;
    }
    for (u64 i = 0; i < ix->refs.size(); ++i)
    {
        ix->refsByName[ix->refs[i].fullName].push_back(i);
        if (!known.count(ix->refs[i].fullName))
        {
            ix->dangling.push_back(i);
        }
    }
    return true;
}

inline bool CdTagNameIsValid(const std::string& s)
{
    if (s.empty())
    {
        return false;
    }
    for (u64 i = 0; i < s.size(); ++i)
    {
        u8 c = (u8)s[i];
        if (!(isalnum(c) || c == '_' || c == '.' || c == ':' || c == '[' || c == ']' || c == ','))
        {
            return false;
        }
    }
    return true;
}

/* Rename device tags and every reference to them, in one pass.
   Keys:   the TagName as shown in the device map ("W6_FIT0101.Alarm_Reset")
           or device-qualified ("PLC1.W6_FIT0101.Alarm_Reset") to pick one
           device when two devices have the same tag name.
   Values: the new TagName, WITHOUT the device prefix.
   All-or-nothing: unknown keys, invalid names or name collisions return
   false with the reasons in report->errors and leave the tree untouched
   (these do not assert -- they are user input).  dryRun = report only.   */
inline bool CdTagsRename(CdNode* root, const std::unordered_map<std::string, std::string>& renames,
                           CdRenameReport* report, bool dryRun = false)
{
    VALIDATE_V(root && report, false);
    *report = CdRenameReport();

    CdTagIndex ix;
    if (!CdTagIndexBuild(root, &ix))
    {
        return false;
    }

    // ---- resolve keys -> tags -------------------------------------------
    std::vector<std::pair<u64, std::string>>     todo;      // tag index, new name
    std::vector<std::string>                     newFull(ix.tags.size());
    std::unordered_map<std::string, std::string> fullMap;   // old full -> new full
    std::unordered_map<std::string, bool>        used;
    for (u64 i = 0; i < ix.tags.size(); ++i)
    {
        const CdTag& t    = ix.tags[i];
        std::string    full = CdTagFullName(&t);
        newFull[i] = full;

        auto it = renames.find(full);
        if (it == renames.end())
        {
            it = renames.find(t.name);
        }
        if (it == renames.end())
        {
            continue;
        }
        used[it->first] = true;
        if (it->second == t.name)
        {
            continue;                                       // no-op
        }
        if (!CdTagNameIsValid(it->second))
        {
            report->errors.push_back("invalid new name \"" + it->second + "\" for " + full);
            continue;
        }
        std::string nf = t.deviceName.empty() ? it->second : t.deviceName + "." + it->second;
        todo.push_back({ i, it->second });
        newFull[i]    = nf;
        fullMap[full] = nf;
    }
    for (const auto& kv : renames)
    {
        if (!used.count(kv.first))
        {
            report->errors.push_back("no tag named \"" + kv.first + "\" in any device map");
        }
    }

    // ---- collisions: final names must stay unique ------------------------
    std::unordered_map<std::string, u64> finalOwner;        // new full -> tag index
    for (u64 i = 0; i < ix.tags.size(); ++i)
    {
        auto ins = finalOwner.emplace(newFull[i], i);
        if (!ins.second)
        {
            report->errors.push_back("name collision: " + CdTagFullName(&ix.tags[ins.first->second]) +
                                     " and " + CdTagFullName(&ix.tags[i]) +
                                     " would both be " + newFull[i]);
        }
    }
    if (!report->errors.empty())
    {
        return false;
    }

    // ---- count / log ----------------------------------------------------
    for (const auto& td : todo)
    {
        const CdTag& t = ix.tags[td.first];
        std::vector<const CdTagRef*> refs = CdTagIndexRefsTo(&ix, &t);
        report->log.push_back(CdTagFullName(&t) + " -> " + td.second + "  (" +
                              std::to_string(refs.size()) + " references)");
        for (const CdTagRef* r : refs)
        {
            report->log.push_back("    " + r->path);
        }
        report->tagsRenamed++;
        report->refsUpdated += refs.size();
    }

    // which Source props change (owner node + prop index), each once
    std::unordered_map<CdNode*, std::vector<u64>> sources;
    for (const CdTagRef& r : ix.refs)
    {
        if (!fullMap.count(r.fullName))
        {
            continue;
        }
        std::vector<u64>& list = sources[r.owner];
        bool seen = false;
        for (u64 p : list)
        {
            if (p == r.sourceProp)
            {
                seen = true;
            }
        }
        if (!seen)
        {
            list.push_back(r.sourceProp);
            report->sourcesChanged++;
        }
    }
    if (dryRun)
    {
        return true;
    }

    // ---- apply: device maps ---------------------------------------------
    for (const auto& td : todo)
    {
        const CdTag& t = ix.tags[td.first];
        t.config->props[t.nameProp].value.str = td.second;
    }

    // ---- apply: every Source blob that mentions a renamed tag -----------
    for (auto& kv : sources)
    {
        for (u64 propIndex : kv.second)
        {
            CdValue&      val  = kv.first->props[propIndex].value;
            std::vector<u8> out;
            u64             pos  = 0;
            for (const CdSourceToken& t : CdSourceScanCommsRefs(val.blob))
            {
                auto f = fullMap.find(t.name);
                if (f == fullMap.end())
                {
                    continue;
                }
                out.insert(out.end(), val.blob.begin() + pos, val.blob.begin() + t.at + 6);  // up to name
                out.insert(out.end(), f->second.begin(), f->second.end());
                out.push_back(0x00);
                out.push_back(0xC4);
                pos = t.at + t.len;
            }
            out.insert(out.end(), val.blob.begin() + pos, val.blob.end());
            val.blob.swap(out);
            val.u = val.blob.size();
        }
    }
    return true;
}

/* Build a rename map for a tag and all its members/elements:
   "W6_FIT0101" -> "W6_FIT0102" also renames "W6_FIT0101.Alarm_Reset",
   "W6_FIT0101[3]" ... but not "W6_FIT01010". Pass a device name to limit
   it to one device (keys are then device-qualified).                     */
inline std::unordered_map<std::string, std::string>
CdTagsPrefixRenames(const CdTagIndex* ix, const std::string& oldBase, const std::string& newBase,
                      const std::string& device = "")
{
    std::unordered_map<std::string, std::string> m;
    VALIDATE_V(ix && !oldBase.empty(), m);
    for (const CdTag& t : ix->tags)
    {
        if (!device.empty() && t.deviceName != device)
        {
            continue;
        }
        bool hit = t.name == oldBase ||
                   (t.name.size() > oldBase.size() &&
                    t.name.compare(0, oldBase.size(), oldBase) == 0 &&
                    (t.name[oldBase.size()] == '.' || t.name[oldBase.size()] == '['));
        if (hit)
        {
            m[device.empty() ? t.name : CdTagFullName(&t)] = newBase + t.name.substr(oldBase.size());
        }
    }
    return m;
}


//
//
//
//
//
//
//

static i32 PrintTagList(CdNode* root)
{
    CdTagIndex ix;
    if (!CdTagIndexBuild(root, &ix))
    {
        return 2;
    }
    printf("%-6s %-40s %5s %4s  %s\n", "Device", "TagName", "Slot", "Type", "Refs");
    for (const CdTag& t : ix.tags)
    {
        printf("%-6s %-40s %5u %4u  %llu\n", t.deviceName.c_str(), t.name.c_str(), t.slot, t.type,
               (unsigned long long)CdTagIndexRefsTo(&ix, &t).size());
    }
    printf("\n%llu tags, %llu references", (unsigned long long)ix.tags.size(),
           (unsigned long long)ix.refs.size());
    if (!ix.dangling.empty())
    {
        printf(", %llu to names not in any device map:\n", (unsigned long long)ix.dangling.size());
        for (u64 i : ix.dangling)
        {
            printf("  %s  @ %s\n", ix.refs[i].fullName.c_str(), ix.refs[i].path.c_str());
        }
    }
    printf("\n");
    return 0;
}
 
static i32 PrintTagRefs(CdNode* root, const std::string& name)
{
    CdTagIndex ix;
    if (!CdTagIndexBuild(root, &ix))
    {
        return 2;
    }
    const CdTag* t = CdTagIndexFind(&ix, name);
    if (!t)
    {
        fprintf(stderr, "no tag \"%s\"\n", name.c_str());
        return 1;
    }
    std::vector<const CdTagRef*> refs = CdTagIndexRefsTo(&ix, t);
    printf("%s  slot %u  type %u  addr 0x%08X  -- %llu references\n",
           CdTagFullName(t).c_str(), t->slot, t->type, t->addr.raw, (unsigned long long)refs.size());
    for (const CdTagRef* r : refs)
    {
        printf("  %s\n", r->path.c_str());
    }
    return 0;
}
 
/* "OLD=NEW" / "OLD.*=NEW" / "PLC1.OLD.*=NEW" -> entries in *renames. */
static bool AddRenameArg(const CdTagIndex* ix, const std::string& arg,
                         std::unordered_map<std::string, std::string>* renames)
{
    u64 eq = arg.find('=');
    if (eq == std::string::npos)
    {
        fprintf(stderr, "bad argument (expected OLD=NEW): %s\n", arg.c_str());
        return false;
    }
    std::string oldName = arg.substr(0, eq);
    std::string newName = arg.substr(eq + 1);
 
    bool isPrefix = oldName.size() > 2 && oldName.compare(oldName.size() - 2, 2, ".*") == 0;
    if (!isPrefix)
    {
        (*renames)[oldName] = newName;
        return true;
    }
 
    oldName.resize(oldName.size() - 2);
    std::string device;                                     // optional "PLC1." prefix
    for (const CdTag& t : ix->tags)
    {
        std::string prefix = t.deviceName + ".";
        if (!t.deviceName.empty() && oldName.compare(0, prefix.size(), prefix) == 0)
        {
            device  = t.deviceName;
            oldName = oldName.substr(prefix.size());
            break;
        }
    }
    std::unordered_map<std::string, std::string> m = CdTagsPrefixRenames(ix, oldName, newName, device);
    if (m.empty())
    {
        fprintf(stderr, "warning: nothing matches %s.*\n", oldName.c_str());
    }
    renames->insert(m.begin(), m.end());
    return true;
}


//
//
//
//
//
//
//
//

static struct ParsedCrimson {
    CdNode* root;
    AsyncData<CdTagIndex> tags;
    std::vector<std::string> new_tags;
    std::string tag_filter;
    std::string tag_status;
    std::vector<std::string> tag_errors;
} s_pc;



CdNode* GetChild(CdNode* root, const char* name)
{
    for (i32 i = 0; i < root->kids.size(); i++)
    {
        if (StringCompare(StringCase_Sensitive, root->kids[i]->name.c_str(), name))
        {
            return root->kids[i];
        }
    }
    return nullptr;
}

void CrimsonInit(CrimsonData** data)
{
    VALIDATE(data && !(*data));
    *data = new CrimsonData();

    //const char* file = "C:/Users/CharlesHoman/Downloads/Well_6_20261028.cd32";
#if 1

    //CdNode* root = CdLoad(file);
    //VALIDATE_M(root, LogLevel_Error, "CdLoad() failed");

    //CdTagIndex ix;
    //CdTagIndexBuild(root, &ix);
    //
    //CdRenameReport rep;
    //std::unordered_map<std::string, std::string> renames;
    ////AddRenameArg(root, &renames, &rep, true);
    //CdTagsRename(root, renames, &rep, true);


#else
    std::string file_data;
    FileRead(file, file_data);
    std::string text;
    CdDecompress((u8*)file_data.c_str(), file_data.size() - 1, &text);   // the "LZ" + FastLZ part

    CdNode* root = CdTreeParse(text);            // root->name == "TreeFile"
    CdNode* c3 = GetChild(root, "C3Data");
    CdNode* system = GetChild(c3, "System");


    //Comms
    CdNode* comms = GetChild(system, "Comms");
    CdNode* ports = GetChild(comms, "Ports"); //?

    //Tags?
    CdNode* tags1 = GetChild(system, "Tags");
    CdNode* tags2 = GetChild(tags1, "Tags");

    //Screens
    CdNode* ui = GetChild(system, "UI");
    CdNode* pages = GetChild(ui, "Pages");

    for (i32 i = 0; i < pages->kids.size(); i++)
    {
        CdNode* list = GetChild(pages->kids[i], "List");
        for (i32 j = 0; j < list->kids.size(); j++)
        {
            CdNode* prim = list->kids[i];
            if (StringFindFirst(prim->name.c_str(), "Group"))
            {
                CdNode* l = prim->kids[0];
                for (i32 k = 0; k < l->kids.size(); k++)
                {
                    CdNode* p = l->kids[k];
                    if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimBevel"))
                    {
                        //Face, Hilite, Shadow
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimLegacyAlarmTicker"))
                    {
                        //Edge, NoAlarmLabel, Format, BlinkRate, AlarmTransition
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimAnimImage"))
                    {
                        //Fill, Edge, ?Image01?
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimTimeDate"))
                    {
                        //DataItem, Fill, Edge
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimTextBox"))
                    {
                        //TextItem, Fill, Edge
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimRubyDataBox"))
                    {
                        //DataItem, Fill, Edge
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimRubyTextBox"))
                    {
                        //TextItem, Fill, Edge
                        i32 test = 1;
                    }
                    else if (StringCompare(StringCase_Sensitive, p->name.c_str(), "PrimDataBox"))
                    {
                        //DataItem, Fill, Edge
                        i32 test = 1;
                    }
                    else
                    {
                        LOG(LogLevel_Warning, "Missing check for primitive: %s", p->name.c_str());
                        FAIL;
                    }
                }
            }
            else
            {
                //prim->
            }
            //CdNode* action = GetChild(, "Action");
        }
    }
#endif
}

struct ParseCrimsonJob : Job
{
    Path filepath;
    void RunJob() override
    {
        ZoneScopedN("ParseCrimsonJob");
        if (filepath.empty() || !fs::exists(filepath))
        {
            LOG(LogLevel_Error, "Failed to find file: %s", ToString(filepath).c_str());
            FAIL;
            return;
        }

        s_pc.tags.Start();
        CdNode* root = CdLoad(ToString(filepath).c_str());
        if (!root)
        {
            LOG(LogLevel_Error, "CdLoad() failed");
            s_pc.tags.End(false);
            FAIL;
            return;
        }

        CdTagIndexBuild(root, &(s_pc.tags.data));
        s_pc.tags.End(true);
    }
};

void CrimsonDestroy(CrimsonData** data)
{
    
}

/* Split pasted text into lines (\r\n, \n or \r). Each line is trimmed of
   spaces/tabs. If a line has a tab (two columns copied from Excel:
   "old <TAB> new"), the LAST column is used. A trailing empty line (the
   newline after the last item) is dropped; empty lines in the middle are
   kept so rows stay aligned with the source list.                        */
static std::vector<std::string> TagPasteSplitLines(const char* text)
{
    std::vector<std::string> lines;
    std::string              cur;
    for (const char* p = text; p && *p; ++p)
    {
        if (*p == '\r' || *p == '\n')
        {
            lines.push_back(cur);
            cur.clear();
            if (*p == '\r' && p[1] == '\n')
            {
                ++p;
            }
        }
        else
        {
            cur.push_back(*p);
        }
    }
    if (!cur.empty())
    {
        lines.push_back(cur);
    }
 
    for (std::string& l : lines)
    {
        u64 tab = l.rfind('\t');
        if (tab != std::string::npos)
        {
            l = l.substr(tab + 1);
        }
        u64 b = l.find_first_not_of(" \t");
        u64 e = l.find_last_not_of(" \t");
        l = (b == std::string::npos) ? std::string() : l.substr(b, e - b + 1);
    }
    return lines;
}

/* Paste shortcut pressed this frame (Ctrl+V, Cmd+V, Shift+Insert)? */
static bool ImguiPasteShortcutPressed()
{
    ImGuiIO& io  = ImGui::GetIO();
    bool     mod = io.KeyCtrl || io.KeySuper;
    return (mod && ImGui::IsKeyPressed(ImGuiKey_V, false)) ||
           (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_Insert, false));
}

/* Row state used for colouring and for the Apply button. */
enum TagRowState
{
    TagRowState_Unchanged,
    TagRowState_Changed,
    TagRowState_Invalid,      // bad characters
    TagRowState_Duplicate,    // would collide with another tag
};
 
/* Multi-line paste waiting for the next frame (see header comment). */
struct TagPastePending
{
    bool                     active = false;
    std::vector<i32>         rows;     // tag indices, in visible order
    std::vector<std::string> lines;
};
static TagPastePending s_tagPaste;

void CrimsonImGui(CrimsonData& data)
{
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    Threading& threading = Threading::GetInstance();
    ImGuiWindowFlags section_flags =
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoMove;

    const bool file_exists = !data.file.empty() && FileExists(ToString(data.file).c_str());

#define FILE_TITLE "Crimson Project File"
    if (ImGui::BeginChild(FILE_TITLE, { 0, 90 }, true, section_flags))
    {
        ZoneScopedN(FILE_TITLE);
        ImguiTextCentered(FILE_TITLE);
        ImGui::NewLine();

        std::function<void(void)> func = [&]() {
            ParseCrimsonJob* job = new ParseCrimsonJob();
            job->filepath = data.file;
            Threading::GetInstance().SubmitJob(job);
            };
        ImguiFilePath("Crimson .cd32 File", "Please select the Crimson project", &data.file, SysFileNavigationFlags_OnlyFiles, func);
    }
    ImGui::EndChild();

    if (FlagIntersects(s_pc.tags.state, AsyncStatus_Completed))
    {

#define TAGADD_TITLE "Crimson Tags"
        if (ImGui::BeginChild(TAGADD_TITLE, { 0, 0 }, true, section_flags))
        {
            ZoneScopedN(TAGADD_TITLE);
            ImguiTextCentered(TAGADD_TITLE);
            ImGui::NewLine();

            std::vector<CdTag>& tags = s_pc.tags.data.tags;
            std::vector<std::string>& newTags = s_pc.new_tags;
            if (newTags.size() != tags.size())
                newTags.resize(tags.size());

            // ---- per-row state: changed / invalid / duplicate ------------------------
            std::vector<TagRowState>           state(tags.size(), TagRowState_Unchanged);
            std::unordered_map<std::string, i32> finalCount;               // final full name -> count
            std::vector<std::string>           finalName(tags.size());
            for (u64 i = 0; i < tags.size(); ++i)
            {
                const std::string& nn = newTags[i];
                bool changed = !nn.empty() && nn != tags[i].name;
                finalName[i] = tags[i].deviceName + "." + (changed ? nn : tags[i].name);
                finalCount[finalName[i]]++;
                if (changed)
                {
                    state[i] = CdTagNameIsValid(nn) ? TagRowState_Changed : TagRowState_Invalid;
                }
            }
            i32 changedCount = 0;
            i32 problemCount = 0;
            for (u64 i = 0; i < tags.size(); ++i)
            {
                if (finalCount[finalName[i]] > 1 && state[i] != TagRowState_Invalid)
                {
                    state[i] = TagRowState_Duplicate;
                }
                changedCount += state[i] != TagRowState_Unchanged;
                problemCount += state[i] == TagRowState_Invalid || state[i] == TagRowState_Duplicate;
            }

            // ---- rows visible after the filter (paste follows this order) ------------
            std::vector<i32> visible;
            visible.reserve(tags.size());
            for (u64 i = 0; i < tags.size(); ++i)
            {
                const std::string& f = s_pc.tag_filter;
                if (f.empty() ||
                    ImStristr(tags[i].name.c_str(), nullptr, f.c_str(), nullptr) ||
                    ImStristr(newTags[i].c_str(), nullptr, f.c_str(), nullptr))
                {
                    visible.push_back((i32)i);
                }
            }

            // ---- toolbar ---------------------------------------------------------
            ImGui::SetNextItemWidth(220.0f);
            ImguiInputTextDynamicSize("##filter", "Filter tags...", s_pc.tag_filter, 0);
            ImGui::SameLine();
            if (ImGui::Button("Copy current names"))
            {
                std::string clip;                                   // visible rows, one per line
                for (i32 i : visible)
                {
                    clip += tags[i].name + "\n";
                }
                ImGui::SetClipboardText(clip.c_str());
                s_pc.tag_status = "Copied " + std::to_string(visible.size()) + " tag names to the clipboard.";
            }
            ImGui::SetItemTooltip("Copy the visible tag names (one per line) to edit in Excel or a text editor,\n"
                "then paste the edited list back into the first box.");
            ImGui::SameLine();
            if (ImGui::Button("Fill with current"))
            {
                for (i32 i : visible)
                {
                    newTags[i] = tags[i].name;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Clear"))
            {
                for (i32 i : visible)
                {
                    newTags[i].clear();
                }
                s_pc.tag_errors.clear();
                s_pc.tag_status.clear();
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(changedCount == 0 || problemCount > 0);
            if (ImGui::Button("Apply rename"))
            {
                std::unordered_map<std::string, std::string> renames;     // full old name -> new
                for (u64 i = 0; i < tags.size(); ++i)
                {
                    if (state[i] == TagRowState_Changed)
                    {
                        renames[CdTagFullName(&tags[i])] = newTags[i];
                    }
                }
                CdRenameReport rep;
                if (CdTagsRename(s_pc.root, renames, &rep))
                {
                    s_pc.tag_status = "Renamed " + std::to_string(rep.tagsRenamed) + " tags and " +
                        std::to_string(rep.refsUpdated) + " references in " +
                        std::to_string(rep.sourcesChanged) + " expressions. Save to write the file.";
                    s_pc.tag_errors.clear();
                    CdTagIndexBuild(s_pc.root, &s_pc.tags.data);          // names changed -> rebuild
                    newTags.assign(s_pc.tags.data.tags.size(), std::string());
                    ImGui::EndDisabled();
                    return;                                                 // tags[] was rebuilt
                }
                s_pc.tag_status = "Nothing renamed:";
                s_pc.tag_errors = rep.errors;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("%d changed", changedCount);
            if (problemCount)
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%d problem(s)", problemCount);
            }
            if (!s_pc.tag_status.empty())
            {
                ImGui::TextWrapped("%s", s_pc.tag_status.c_str());
            }
            for (const std::string& e : s_pc.tag_errors)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "  %s", e.c_str());
            }

            // ---- table -------------------------------------------------------------
            const ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                ImGuiTableFlags_BordersOuter | ImGuiTableFlags_ScrollY |
                ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp;
            if (!ImGui::BeginTable("##crimson_tags", 4, tableFlags, ImVec2(0.0f, -FLT_MIN)))
            {
                return;
            }
            ImGui::TableSetupScrollFreeze(0, 1);                               // header stays visible
            ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Current tag", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("New tag", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Refs", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();

            i32 pasteRow = -1;                                      // visible[] position pasted into

            ImGuiListClipper clipper;
            clipper.Begin((i32)visible.size());
            while (clipper.Step())
            {
                for (i32 row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
                {
                    const i32      i = visible[row];
                    const CdTag& tag = tags[i];
                    ImGui::TableNextRow();
                    ImGui::PushID(i);

                    switch (state[i])
                    {
                    case TagRowState_Changed:
                    {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(40, 110, 60, 90));
                    } break;
                    case TagRowState_Invalid:
                    case TagRowState_Duplicate:
                    {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(150, 40, 40, 110));
                    } break;
                    default: break;
                    }

                    ImGui::TableSetColumnIndex(0);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%d", i + 1);

                    ImGui::TableSetColumnIndex(1);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(tag.name.c_str());

                    ImGui::TableSetColumnIndex(2);
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    ImguiInputTextDynamicSize("##new", tag.name.c_str(), newTags[i], 0);
                    if (ImGui::IsItemActive() && ImguiPasteShortcutPressed())
                    {
                        const char* clip = ImGui::GetClipboardText();
                        if (clip && (strchr(clip, '\n') || strchr(clip, '\r')))
                        {
                            pasteRow = row;                         // handled after the loop
                        }
                    }
                    if (state[i] == TagRowState_Invalid && ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Allowed: letters, digits, _ . : [ ] ,");
                    }
                    else if (state[i] == TagRowState_Duplicate && ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("Another tag already has (or will get) this name.");
                    }

                    ImGui::TableSetColumnIndex(3);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%d", (i32)CdTagIndexRefsTo(&s_pc.tags.data, &tag).size());

                    ImGui::PopID();
                }
            }
            ImGui::EndTable();

            // ---- multi-line paste, frame 2: write the lines -------------------------
            // (after this frame's widgets ran ImGui's deactivation re-apply)
            if (s_tagPaste.active)
            {
                for (u64 k = 0; k < s_tagPaste.rows.size(); ++k)
                {
                    if (s_tagPaste.rows[k] < (i32)newTags.size())
                    {
                        newTags[s_tagPaste.rows[k]] = s_tagPaste.lines[k];
                    }
                }
                s_tagPaste = TagPastePending();
            }

            // ---- multi-line paste, frame 1: split, pick target rows, drop focus ------
            if (pasteRow >= 0)
            {

                std::vector<std::string> lines = TagPasteSplitLines(ImGui::GetClipboardText());
                s_tagPaste = TagPastePending();
                s_tagPaste.active = true;
                u64 n = 0;
                for (; n < lines.size() && pasteRow + (i32)n < (i32)visible.size(); ++n)
                {
                    s_tagPaste.rows.push_back(visible[pasteRow + n]);
                    s_tagPaste.lines.push_back(lines[n]);
                }
                ImGui::ClearActiveID();                             // stop editing the pasted-into box
                s_pc.tag_status = "Pasted " + std::to_string(n) + " line(s) starting at row " +
                    std::to_string(visible[pasteRow] + 1) + ".";
                if (n < lines.size())
                {
                    s_pc.tag_status += " " + std::to_string(lines.size() - n) + " line(s) did not fit (past the last row).";
                }
            }
        }
        ImGui::EndChild();
    }
}
