#include "Crimson.h"
#include "ImguiHelper.h"
#include "imgui_internal.h"

//========================
//       WARNING
//       AI SLOP
//========================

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

/* ----------------------------------------------------------------------- */
/*  Base tags (UDT instances)                                               */
/* ----------------------------------------------------------------------- */
/*
   Logix UDT members appear in the device map as separate tags:
       W6_PIT0170.Value, W6_PIT0170.Low_Alarm_SP, W6_PIT0170.HighHigh_Alarm_SP ...
   A "base tag" is the part before the first '.' or '[' -- "W6_PIT0170" --
   and groups all of them. Plain tags (W6_24VDC_POWER_FAIL) are a group of
   one. Program-scoped names keep their scope: "Program:Main.Pump.Run" ->
   base "Program:Main.Pump".
   Renaming a base renames every member (CdTagsPrefixRenames) and, through
   CdTagsRename, every reference to every member.
*/
struct CdTagGroup
{
    std::string      deviceName;         // "PLC1"
    std::string      base;               // "W6_PIT0170"
    std::vector<u64> tags;               // indices into CdTagIndex.tags
    u64              refCount = 0;       // references to all members
};

/* "W6_PIT0170.Value" -> "W6_PIT0170", "Arr[3].X" -> "Arr",
   "Program:Main.Pump.Run" -> "Program:Main.Pump".                         */
inline std::string CdTagBaseName(const std::string& name)
{
    u64 start = 0;
    if (name.compare(0, 8, "Program:") == 0)
    {
        u64 dot = name.find('.');
        if (dot == std::string::npos)
        {
            return name;
        }
        start = dot + 1;                                    // skip "Program:Main."
    }
    u64 end = name.find_first_of(".[", start);
    return end == std::string::npos ? name : name.substr(0, end);
}

/* Group ix->tags by device + base name, in order of first appearance. */
inline bool CdTagGroupsBuild(const CdTagIndex* ix, std::vector<CdTagGroup>* out)
{
    VALIDATE_V(ix && out, false);
    out->clear();
    std::unordered_map<std::string, u64> byKey;            // "PLC1" + '\n' + base -> group
    for (u64 i = 0; i < ix->tags.size(); ++i)
    {
        const CdTag& t    = ix->tags[i];
        std::string  base = CdTagBaseName(t.name);
        std::string  key  = t.deviceName + "\n" + base;
        auto it = byKey.find(key);
        u64  g;
        if (it == byKey.end())
        {
            g = out->size();
            byKey[key] = g;
            CdTagGroup grp;
            grp.deviceName = t.deviceName;
            grp.base       = base;
            out->push_back(grp);
        }
        else
        {
            g = it->second;
        }
        (*out)[g].tags.push_back(i);
        auto refs = ix->refsByName.find(CdTagFullName(&t));
        if (refs != ix->refsByName.end())
        {
            (*out)[g].refCount += refs->second.size();
        }
    }
    return true;
}

/* True for a UDT instance (members like Base.Value), false for a plain tag. */
inline bool CdTagGroupIsUdt(const CdTagIndex* ix, const CdTagGroup* g)
{
    VALIDATE_V(ix && g && !g->tags.empty(), false);
    return g->tags.size() > 1 || ix->tags[g->tags[0]].name != g->base;
}

/* Rename map for "this group's base -> newBase" (all members, one device). */
inline std::unordered_map<std::string, std::string>
CdTagGroupRenames(const CdTagIndex* ix, const CdTagGroup* g, const std::string& newBase)
{
    std::unordered_map<std::string, std::string> m;
    VALIDATE_V(ix && g, m);
    for (u64 i : g->tags)
    {
        const CdTag& t = ix->tags[i];
        m[CdTagFullName(&t)] = newBase + t.name.substr(g->base.size());
    }
    return m;
}

/* ----------------------------------------------------------------------- */
/*  PLC tag file (Logix L5K / L5X export)                                   */
/* ----------------------------------------------------------------------- */
/*
   The .cd32 only stores tags Crimson has MAPPED (the device tag map). The
   full controller tag list lives in the Logix export Crimson imports from;
   its path is stored in the device Config:
       LoadFile = 1
       Path     = "D:\PLC Programs\...\Well_6_20261019_TEST.L5K"
   CdPlcTagsLoad() reads that file (L5K text or L5X XML) and returns every
   controller-scoped and program-scoped tag ("Program:Main.Tag"). UDT
   members are not listed separately -- one entry per base tag, matching
   the base-tag rows (CdTagGroup).
*/
struct CdPlcTag
{
    std::string name;            // "W6_PIT0170" or "Program:MainProgram.Step"
    std::string type;            // "AnalogIn", "DINT[10]", "BOOL"; alias target for aliases
    std::string description;
    bool        alias = false;   // "Name OF Target" / TagType="Alias"
};

inline std::string CdTrim(const std::string& s)
{
    u64 b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
    {
        return std::string();
    }
    u64 e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

inline bool CdPlcIsIdentChar(u8 c)
{
    return isalnum(c) || c == '_';
}

/* L5K string body starting after the opening quote: "$Q" quote, "$N" new
   line, "$$" dollar, "$'" apostrophe, "$T" tab, "$R" return. Stops at the
   closing quote; *end = index after it.                                  */
inline std::string CdPlcL5KString(const std::string& s, u64 start, u64* end)
{
    std::string r;
    u64 i = start;
    while (i < s.size() && s[i] != '"')
    {
        if (s[i] == '$' && i + 1 < s.size())
        {
            i8 e = (i8)toupper((u8)s[i + 1]);
            if      (e == 'Q' || e == '"')  { r.push_back('"');  }
            else if (e == 'N' || e == 'L')  { r.push_back('\n'); }
            else if (e == 'T')              { r.push_back('\t'); }
            else if (e == 'R')              { r.push_back('\r'); }
            else if (e == '$')              { r.push_back('$');  }
            else if (e == '\'')             { r.push_back('\''); }
            else                            { r.push_back(s[i + 1]); }
            i += 2;
            continue;
        }
        r.push_back(s[i]);
        ++i;
    }
    if (end)
    {
        *end = i < s.size() ? i + 1 : i;
    }
    return r;
}

/* One TAG-section statement (without the ';') -> CdPlcTag. */
inline bool CdPlcL5KParseDecl(const std::string& stmt, const std::string& program, CdPlcTag* out)
{
    std::string s = CdTrim(stmt);
    u64 i = 0;
    while (i < s.size() && CdPlcIsIdentChar((u8)s[i]))
    {
        ++i;
    }
    if (i == 0)
    {
        return false;                                       // not a declaration
    }
    CdPlcTag t;
    std::string name = s.substr(0, i);
    t.name = program.empty() ? name : "Program:" + program + "." + name;

    std::string rest = CdTrim(s.substr(i));
    if (rest.size() > 3 && (rest.compare(0, 2, "OF") == 0 || rest.compare(0, 2, "of") == 0) &&
        (rest[2] == ' ' || rest[2] == '\t'))
    {
        t.alias = true;
        std::string target = CdTrim(rest.substr(3));
        u64 stop = target.find_first_of(" \t(");
        t.type = stop == std::string::npos ? target : target.substr(0, stop);
    }
    else if (!rest.empty() && rest[0] == ':' && (rest.size() < 2 || rest[1] != '='))
    {
        std::string type = rest.substr(1);
        u64 stop = std::string::npos;
        for (u64 k = 0; k < type.size(); ++k)
        {
            if (type[k] == '(' || (type[k] == ':' && k + 1 < type.size() && type[k + 1] == '='))
            {
                stop = k;
                break;
            }
        }
        t.type = CdTrim(stop == std::string::npos ? type : type.substr(0, stop));
    }
    else
    {
        return false;
    }

    // Description := "..."   (inside the attribute list)
    const std::string lower = GetLower(s);
    u64 d = lower.find("description");
    while (d != std::string::npos)
    {
        u64 k = d + 11;
        while (k < s.size() && (s[k] == ' ' || s[k] == '\t' || s[k] == '\r' || s[k] == '\n')) { ++k; }
        if (k + 1 < s.size() && s[k] == ':' && s[k + 1] == '=')
        {
            k += 2;
            while (k < s.size() && (s[k] == ' ' || s[k] == '\t' || s[k] == '\r' || s[k] == '\n')) { ++k; }
            if (k < s.size() && s[k] == '"')
            {
                t.description = CdPlcL5KString(s, k + 1, nullptr);
                break;
            }
        }
        d = lower.find("description", d + 11);
    }
    *out = t;
    return true;
}

/* RSLogix/Studio 5000 .L5K text export. */
inline bool CdPlcTagsParseL5K(const std::string& text, std::vector<CdPlcTag>* out)
{
    VALIDATE_V(out, false);
    out->clear();

    // 1) drop (* ... *) comments (outside strings), keep line breaks
    std::string clean;
    clean.reserve(text.size());
    bool inStr = false;
    for (u64 i = 0; i < text.size(); ++i)
    {
        i8 c = (i8)text[i];
        if (inStr)
        {
            clean.push_back((char)c);
            if (c == '$' && i + 1 < text.size())
            {
                clean.push_back(text[++i]);
            }
            else if (c == '"')
            {
                inStr = false;
            }
        }
        else if (c == '"')
        {
            inStr = true;
            clean.push_back((char)c);
        }
        else if (c == '(' && i + 1 < text.size() && text[i + 1] == '*')
        {
            u64 e = text.find("*)", i + 2);
            e = e == std::string::npos ? text.size() : e + 2;
            for (u64 k = i; k < e; ++k)
            {
                clean.push_back(text[k] == '\n' ? '\n' : ' ');
            }
            i = e - 1;
        }
        else
        {
            clean.push_back((char)c);
        }
    }

    // 2) sections: PROGRAM/PHASE name ... END_PROGRAM/END_PHASE, TAG ... END_TAG
    std::string program;
    bool        inTag = false;
    std::string stmt;
    i32         depth = 0;
    inStr = false;
    u64 pos = 0;
    while (pos < clean.size())
    {
        u64 eol = clean.find('\n', pos);
        if (eol == std::string::npos)
        {
            eol = clean.size();
        }
        std::string line = clean.substr(pos, eol - pos);
        pos = eol + 1;

        if (CdTrim(stmt).empty() && !inStr)
        {
            std::string t = CdTrim(line);
            u64 sp = t.find_first_of(" \t(");
            std::string first = sp == std::string::npos ? t : t.substr(0, sp);
            if (!inTag)
            {
                if (first == "PROGRAM" || first == "PHASE")
                {
                    std::string rest = CdTrim(sp == std::string::npos ? std::string() : t.substr(sp));
                    u64 n = 0;
                    while (n < rest.size() && CdPlcIsIdentChar((u8)rest[n])) { ++n; }
                    program = rest.substr(0, n);
                }
                else if (first == "END_PROGRAM" || first == "END_PHASE")
                {
                    program.clear();
                }
                else if (first == "TAG" && CdTrim(t.substr(3)).empty())
                {
                    inTag = true;
                    stmt.clear();
                    depth = 0;
                }
                continue;
            }
            if (first == "END_TAG")
            {
                inTag = false;
                stmt.clear();
                continue;
            }
        }
        if (!inTag)
        {
            continue;
        }

        // collect statements; ';' at depth 0 outside strings ends one
        for (u64 i = 0; i < line.size(); ++i)
        {
            i8 c = (i8)line[i];
            stmt.push_back((char)c);
            if (inStr)
            {
                if (c == '$' && i + 1 < line.size())
                {
                    stmt.push_back(line[++i]);
                }
                else if (c == '"')
                {
                    inStr = false;
                }
                continue;
            }
            if (c == '"')                  { inStr = true; }
            else if (c == '(' || c == '[') { ++depth; }
            else if (c == ')' || c == ']') { depth = depth > 0 ? depth - 1 : 0; }
            else if (c == ';' && depth == 0)
            {
                stmt.pop_back();
                CdPlcTag tag;
                if (CdPlcL5KParseDecl(stmt, program, &tag))
                {
                    out->push_back(tag);
                }
                stmt.clear();
            }
        }
        stmt.push_back('\n');
    }
    return true;
}

inline std::string CdXmlUnescape(const std::string& s)
{
    std::string r;
    for (u64 i = 0; i < s.size(); ++i)
    {
        if (s[i] == '&')
        {
            const char* ent[]  = { "&amp;", "&lt;", "&gt;", "&quot;", "&apos;" };
            const i8    repl[] = { '&', '<', '>', '"', '\'' };
            bool hit = false;
            for (i32 k = 0; k < 5 && !hit; ++k)
            {
                u64 len = strlen(ent[k]);
                if (s.compare(i, len, ent[k]) == 0)
                {
                    r.push_back((char)repl[k]);
                    i += len - 1;
                    hit = true;
                }
            }
            if (hit)
            {
                continue;
            }
        }
        r.push_back(s[i]);
    }
    return r;
}

/* attr="value" inside one XML start tag (text between '<' and '>'). */
inline std::string CdXmlAttr(const std::string& tag, const std::string& attr)
{
    std::string key = " " + attr + "=\"";
    u64 a = tag.find(key);
    if (a == std::string::npos)
    {
        return std::string();
    }
    a += key.size();
    u64 b = tag.find('"', a);
    return CdXmlUnescape(tag.substr(a, b == std::string::npos ? std::string::npos : b - a));
}

/* End of an XML start tag beginning at `at` ('<'), quote aware. */
inline u64 CdXmlTagEnd(const std::string& s, u64 at)
{
    bool inQ = false;
    for (u64 i = at; i < s.size(); ++i)
    {
        if (s[i] == '"')
        {
            inQ = !inQ;
        }
        else if (s[i] == '>' && !inQ)
        {
            return i;
        }
    }
    return std::string::npos;
}

/* Studio 5000 .L5X XML export: <Controller><Tags><Tag .../> and
   <Program Name="X"><Tags><Tag .../>. AOI local tags (<LocalTag>) and
   UDT members (<Member>) are not tags and are skipped.                    */
inline bool CdPlcTagsParseL5X(const std::string& text, std::vector<CdPlcTag>* out)
{
    VALIDATE_V(out, false);
    out->clear();
    std::vector<std::string> programs;                      // scope stack
    u64 pos = 0;
    for (;;)
    {
        u64 pOpen  = text.find("<Program ", pos);
        u64 pClose = text.find("</Program>", pos);
        u64 pTag   = text.find("<Tag ", pos);
        u64 next   = pOpen < pClose ? pOpen : pClose;
        next       = pTag < next ? pTag : next;
        if (next == std::string::npos)
        {
            break;
        }
        u64 end = CdXmlTagEnd(text, next);
        if (end == std::string::npos)
        {
            break;
        }
        std::string head = text.substr(next, end - next);
        bool selfClosing = end > 0 && text[end - 1] == '/';

        if (next == pClose)
        {
            if (!programs.empty())
            {
                programs.pop_back();
            }
            pos = next + 10;
            continue;
        }
        if (next == pOpen)
        {
            if (!selfClosing)
            {
                programs.push_back(CdXmlAttr(head, "Name"));
            }
            pos = end + 1;
            continue;
        }

        // <Tag ...>
        CdPlcTag t;
        std::string name = CdXmlAttr(head, "Name");
        t.name  = programs.empty() ? name : "Program:" + programs.back() + "." + name;
        t.alias = CdXmlAttr(head, "TagType") == "Alias";
        t.type  = t.alias ? CdXmlAttr(head, "AliasFor") : CdXmlAttr(head, "DataType");
        std::string dims = CdXmlAttr(head, "Dimensions");
        if (!t.alias && !dims.empty())
        {
            t.type += "[" + dims + "]";
        }
        pos = end + 1;
        if (!selfClosing)
        {
            u64 close = text.find("</Tag>", pos);
            u64 d     = text.find("<Description>", pos);
            if (d != std::string::npos && (close == std::string::npos || d < close))
            {
                u64 de = text.find("</Description>", d);
                std::string body = text.substr(d + 13, de == std::string::npos ? std::string::npos : de - d - 13);
                u64 c0 = body.find("<![CDATA[");
                if (c0 != std::string::npos)
                {
                    u64 c1 = body.find("]]>", c0);
                    body = body.substr(c0 + 9, c1 == std::string::npos ? std::string::npos : c1 - c0 - 9);
                }
                else
                {
                    body = CdXmlUnescape(body);
                }
                t.description = CdTrim(body);
            }
            if (close != std::string::npos)
            {
                pos = close + 6;
            }
        }
        if (!name.empty())
        {
            out->push_back(t);
        }
    }
    return true;
}

/* Read an L5K or L5X file (detected by content). */
inline bool CdPlcTagsLoad(const std::string& path, std::vector<CdPlcTag>* out)
{
    VALIDATE_V(out, false);
    std::string text;
    if (!FileRead(path.c_str(), text))
    {
        return false;
    }
    while (!text.empty() && text.back() == '\0')
    {
        text.pop_back();
    }
    if (text.size() >= 3 && (u8)text[0] == 0xEF && (u8)text[1] == 0xBB && (u8)text[2] == 0xBF)
    {
        text.erase(0, 3);                                   // UTF-8 BOM
    }
    u64 first = text.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && text[first] == '<')
    {
        return CdPlcTagsParseL5X(text, out);
    }
    return CdPlcTagsParseL5K(text, out);
}

/* PLC tag file Crimson imported from (device Config "Path" with
   LoadFile = 1). "" if none. *deviceName = the device it belongs to.      */
inline std::string CdTagIndexPlcFilePath(const CdTagIndex* ix, std::string* deviceName)
{
    VALIDATE_V(ix, std::string());
    for (const CdTag& t : ix->tags)
    {
        std::string path = CdNodeGetStr(t.config, "Path");
        if (!path.empty() && CdNodeGetInt(t.config, "LoadFile") != 0)
        {
            if (deviceName)
            {
                *deviceName = t.deviceName;
            }
            return path;
        }
    }
    if (deviceName)
    {
        *deviceName = ix->tags.empty() ? std::string() : ix->tags[0].deviceName;
    }
    return std::string();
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

/* One row of the tag table: a Crimson base tag, a PLC-file tag, or both. */
struct CrimsonTagRow
{
    std::string deviceName;                      // "PLC1"
    std::string base;                            // "W6_PIT0170"
    std::string sortKey;                         // lower-case base, for the A-Z sort
    i32         group = -1;                      // s_pc.groups index (-1: not in Crimson)
    i32         plc   = -1;                      // s_pc.plc_tags index (-1: not in PLC file)
};

static struct ParsedCrimson {
    CdNode*                    root = nullptr;   // owned; freed on reload / CrimsonDestroy
    std::string                source_file;      // the .cd32 that was loaded
    bool                       unsaved = false;  // renames applied since load / last save
    AsyncData<CdTagIndex>      tags;
    std::vector<CdTagGroup>    groups;           // base tags (UDT instances) in Crimson
    std::vector<CdPlcTag>      plc_tags;         // every tag in the PLC tag file (L5K/L5X)
    std::string                plc_device;       // device the PLC file belongs to ("PLC1")
    Path                       plc_file;
    std::string                plc_status;
    std::vector<CrimsonTagRow> rows;             // groups + PLC-only tags
    std::vector<std::string>   new_tags;         // one per row
    std::vector<i32>           order;            // display order (row indices); clear() to re-sort
    bool                       sort_by_name = false;
    i32                        show = 0;         // CrimsonTagShow
    std::string                tag_filter;
    std::string                tag_status;
    std::vector<std::string>   tag_errors;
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
}

static void CrimsonLoadPlcFile(const std::string& path);
static void CrimsonTagsRowsBuild();

struct ParseCrimsonJob : Job
{
    Path filepath;
    Atomic<AsyncStatus>* load_status = nullptr;
    void RunJob() override
    {
        ZoneScopedN("ParseCrimsonJob");
        if (load_status)
            *load_status = AsyncStatus_Fetching;
        if (filepath.empty() || !fs::exists(filepath))
        {
            LOG(LogLevel_Error, "Failed to find file: %s", ToString(filepath).c_str());
            //FAIL;
            if (load_status)
                *load_status = AsyncStatus_FetchedFailed;
            return;
        }

        s_pc.tags.Start();
        CdNode* root = CdLoad(ToString(filepath).c_str());
        if (!root)
        {
            LOG(LogLevel_Error, "CdLoad() failed");
            s_pc.tags.End(false);
            FAIL;
            if (load_status)
                *load_status = AsyncStatus_FetchedFailed;
            return;
        }

        CdNodeDestroy(s_pc.root);                       // previous project, if any
        s_pc.root        = root;                        // keep it: Apply/Save need the tree
        s_pc.source_file = ToString(filepath);
        s_pc.unsaved     = false;
        CdTagIndexBuild(root, &(s_pc.tags.data));
        CdTagGroupsBuild(&s_pc.tags.data, &s_pc.groups);

        // full PLC tag list from the L5K/L5X Crimson imported (path stored in the device Config)
        std::string plcPath = CdTagIndexPlcFilePath(&s_pc.tags.data, &s_pc.plc_device);
        s_pc.plc_file = Path(plcPath);
        CrimsonLoadPlcFile(plcPath);

        s_pc.new_tags.clear();
        CrimsonTagsRowsBuild();
        s_pc.tag_status.clear();
        s_pc.tag_errors.clear();
        s_pc.tags.End(true);
        if (load_status)
            *load_status = AsyncStatus_FetchedSuccess;
    }
};

void CrimsonDestroy(CrimsonData** data)
{
    CdNodeDestroy(s_pc.root);
    s_pc.root = nullptr;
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
    TagRowState_NotInPlc,     // changed, but the new name is not in the PLC tag file (warning)
    TagRowState_Invalid,      // bad characters
    TagRowState_Duplicate,    // would collide with another base tag
};

/* Is the tag used? */
enum CrimsonTagUse
{
    CrimsonTagUse_Used,       // in Crimson and referenced by screens/tags/...
    CrimsonTagUse_Unused,     // in Crimson's tag map, nothing references it
    CrimsonTagUse_PlcOnly,    // only in the PLC tag file -- nothing to rename
};

/* "Show" filter */
enum CrimsonTagShow
{
    CrimsonTagShow_All,
    CrimsonTagShow_InCrimson,
    CrimsonTagShow_Used,
    CrimsonTagShow_Unused,
    CrimsonTagShow_PlcOnly,
};

/* Multi-line paste waiting for the next frame: when a box loses focus,
   ImGui re-applies its last edit buffer on the next frame, which would
   overwrite values written in the same frame.                            */
struct TagPastePending
{
    bool                     active = false;
    std::vector<i32>         rows;     // row indices, in visible order
    std::vector<std::string> lines;
};
static TagPastePending s_tagPaste;

static const ImU32 s_tagUseColor[] =
{
    IM_COL32( 90, 200, 110, 255),      // Used
    IM_COL32(230, 180,  60, 255),      // Unused
    IM_COL32(140, 140, 140, 255),      // PLC only
};
static const char* s_tagUseName[] = { "Used", "Unused", "PLC only" };
#define CRIMSON_TAG_MISSING_COLOR IM_COL32(235, 90, 90, 255)

static CrimsonTagUse CrimsonTagRowUse(const CrimsonTagRow& r)
{
    if (r.group < 0)
    {
        return CrimsonTagUse_PlcOnly;
    }
    return s_pc.groups[r.group].refCount ? CrimsonTagUse_Used : CrimsonTagUse_Unused;
}

static std::string CrimsonTagRowKey(const std::string& device, const std::string& base)
{
    return GetLower(device + "\n" + base);                   // Logix names are case-insensitive
}

/* Data type to show: PLC file if loaded, else Crimson's TagType code. */
static std::string CrimsonTagRowType(const CrimsonTagRow& r)
{
    if (r.plc >= 0)
    {
        const CdPlcTag& p = s_pc.plc_tags[r.plc];
        return p.alias ? "alias of " + p.type : p.type;
    }
    const CdTagGroup& g = s_pc.groups[r.group];
    if (CdTagGroupIsUdt(&s_pc.tags.data, &g))
    {
        return "UDT";
    }
    switch (s_pc.tags.data.tags[g.tags[0]].type)
    {
        case CdTagType_Bool: return "BOOL";
        case CdTagType_Int:  return "INT";
        case CdTagType_DInt: return "DINT";
        case CdTagType_Real: return "REAL";
        default:             return "type " + std::to_string(s_pc.tags.data.tags[g.tags[0]].type);
    }
}

/* Rebuild s_pc.rows = Crimson base tags + PLC-file tags not in Crimson.
   Typed new names are kept (by name), the display order is re-sorted.    */
static void CrimsonTagsRowsBuild()
{
    std::unordered_map<std::string, std::string> keep;
    for (u64 r = 0; r < s_pc.rows.size() && r < s_pc.new_tags.size(); ++r)
    {
        if (!s_pc.new_tags[r].empty())
        {
            keep[CrimsonTagRowKey(s_pc.rows[r].deviceName, s_pc.rows[r].base)] = s_pc.new_tags[r];
        }
    }

    std::vector<CrimsonTagRow>&          rows = s_pc.rows;
    std::unordered_map<std::string, i32> byKey;
    rows.clear();
    for (u64 g = 0; g < s_pc.groups.size(); ++g)
    {
        CrimsonTagRow r;
        r.deviceName = s_pc.groups[g].deviceName;
        r.base       = s_pc.groups[g].base;
        r.group      = (i32)g;
        r.sortKey    = GetLower(r.base);
        byKey[CrimsonTagRowKey(r.deviceName, r.base)] = (i32)rows.size();
        rows.push_back(r);
    }
    for (u64 p = 0; p < s_pc.plc_tags.size(); ++p)
    {
        std::string key = CrimsonTagRowKey(s_pc.plc_device, s_pc.plc_tags[p].name);
        auto it = byKey.find(key);
        if (it != byKey.end())
        {
            rows[it->second].plc = (i32)p;
            continue;
        }
        CrimsonTagRow r;
        r.deviceName = s_pc.plc_device;
        r.base       = s_pc.plc_tags[p].name;
        r.plc        = (i32)p;
        r.sortKey    = GetLower(r.base);
        byKey[key]   = (i32)rows.size();
        rows.push_back(r);
    }

    s_pc.new_tags.assign(rows.size(), std::string());
    for (u64 r = 0; r < rows.size(); ++r)
    {
        auto it = keep.find(CrimsonTagRowKey(rows[r].deviceName, rows[r].base));
        if (it != keep.end())
        {
            s_pc.new_tags[r] = it->second;
        }
    }
    s_pc.order.clear();
}

/* Load the PLC tag file (L5K/L5X) into s_pc.plc_tags. Rows are rebuilt
   by the caller.                                                          */
static void CrimsonLoadPlcFile(const std::string& path)
{
    s_pc.plc_tags.clear();
    if (path.empty())
    {
        s_pc.plc_status = "No PLC tag file -- only tags in the Crimson project are listed.";
        return;
    }
    if (!FileExists(path.c_str()))
    {
        s_pc.plc_status = "PLC tag file not found: " + path;
        return;
    }
    std::vector<CdPlcTag> tags;
    if (!CdPlcTagsLoad(path, &tags))
    {
        s_pc.plc_status = "Could not read PLC tag file: " + path;
        return;
    }
    s_pc.plc_tags.swap(tags);
    s_pc.plc_file   = Path(path);
    s_pc.plc_status = std::to_string(s_pc.plc_tags.size()) + " tags in the PLC tag file.";
}

/* Is newBase usable as a base tag name for this row? */
static bool TagBaseNameIsValid(const CrimsonTagRow& r, const std::string& newBase)
{
    if (!CdTagNameIsValid(newBase) || newBase.find_first_of("[],") != std::string::npos)
    {
        return false;
    }
    bool scoped = r.base.compare(0, 8, "Program:") == 0;     // "Program:Main.Pump"
    u64  dots   = 0;
    for (i8 c : newBase)
    {
        dots += c == '.';
    }
    return scoped ? (newBase.compare(0, 8, "Program:") == 0 && dots == 1) : dots == 0;
}

/* Rebuild s_pc.order: file order, or sorted A-Z by tag name (natural
   order, case-insensitive like Logix: MIDNIGHT < W6_FIT0101 < W6_FIT0130,
   W6_FIT2 < W6_FIT10). With more than one device, grouped by device first.
   Sorts row INDICES, not the rows: QuickSort swaps raw bytes, which is not
   safe for structs holding std::string, and new_tags[] stays matched to
   rows[] by index.
   Comparator convention (same as the Modicon sort): positive = a first.  */
static void CrimsonTagsSortOrder()
{
    ZoneScopedN("Sort tags");
    std::vector<i32>& order = s_pc.order;
    order.resize(s_pc.rows.size());
    for (u64 i = 0; i < order.size(); ++i)
    {
        order[i] = (i32)i;
    }
    if (!s_pc.sort_by_name || order.size() < 2)
    {
        return;
    }

    auto func = [](const void* _a, const void* _b) {
        const CrimsonTagRow* a = &s_pc.rows[*(const i32*)_a];
        const CrimsonTagRow* b = &s_pc.rows[*(const i32*)_b];

        //sort by device (PLC1, PLC2, ...)
        if (a->deviceName != b->deviceName)
            return -StringNaturalCompare(a->deviceName.c_str(), b->deviceName.c_str());

        //sort by tagname, A-Z (lower-case keys: Logix names are case-insensitive)
        const i32 c = StringNaturalCompare(a->sortKey.c_str(), b->sortKey.c_str());
        if (c != 0)
            return -c;

        //same name in different case: keep it stable
        return -StringNaturalCompare(a->base.c_str(), b->base.c_str());
        };
    QuickSort((u8*)order.data(), (i32)order.size(), sizeof(order[0]), func);
}

/* "C:/path/Well_6.cd32" -> "C:/path/Well_6_modified.cd32". Works whether
   PathGetExtension() returns "cd32" or ".cd32".                          */
static std::string CrimsonModifiedPath(const std::string& path)
{
    std::string ext  = PathGetExtension(path);
    std::string base = ext.empty() ? path : PathRemoveExtension(path);
    StringRemoveTrailing(base, '.');
    if (!ext.empty() && ext[0] != '.')
    {
        ext = "." + ext;
    }
    return base + "_modified" + ext;
}

/* Coloured dot + word for the Status column. */
static void CrimsonTagStatusCell(const CrimsonTagRow& r)
{
    CrimsonTagUse use   = CrimsonTagRowUse(r);
    ImU32         color = s_tagUseColor[use];
    const float   h     = ImGui::GetFrameHeight();
    const float   rad   = 4.0f;
    ImVec2        p     = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + rad + 1.0f, p.y + h * 0.5f), rad, color);
    ImGui::Dummy(ImVec2(rad * 2.0f + 4.0f, h));
    ImGui::SameLine();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", s_tagUseName[use]);

    // in Crimson but not in the loaded PLC tag file -> comms will fail
    if (r.group >= 0 && r.plc < 0 && !s_pc.plc_tags.empty())
    {
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(CRIMSON_TAG_MISSING_COLOR), "not in PLC");
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("This tag is in the Crimson project but not in the PLC tag file.\n"
                              "It was renamed or deleted in the PLC, or the file is out of date.");
        }
    }
}

/* Contents of the "Crimson Tags" child window. Safe to return early:
   the caller always calls EndChild().                                      */
static void CrimsonTagsPanel()
{
    CdTagIndex&                 ix      = s_pc.tags.data;
    std::vector<CdTagGroup>&    groups  = s_pc.groups;
    std::vector<CrimsonTagRow>& rows    = s_pc.rows;
    std::vector<std::string>&   newTags = s_pc.new_tags;    // one per row
    if (newTags.size() != rows.size())
    {
        newTags.resize(rows.size());
    }
    if (s_pc.order.size() != rows.size())
    {
        CrimsonTagsSortOrder();                             // after load / rename / toggle
    }

    // ---- PLC tag file --------------------------------------------------------
    {
        std::function<void(void)> func = [&]() {
            CrimsonLoadPlcFile(ToString(s_pc.plc_file));
            CrimsonTagsRowsBuild();
            };
        std::string filters[] = { "L5K", "L5X" };
        ImguiFilePath("PLC tag file (.L5K / .L5X)", "Logix export with all controller tags",
                      &s_pc.plc_file, SysFileNavigationFlags_OnlyFiles, func, CreateArrayView(filters));
        ImGui::TextDisabled("%s", s_pc.plc_status.c_str());
    }

    // ---- per-row state: changed / not in PLC / invalid / duplicate -----------
    std::unordered_map<std::string, bool> inPlc;            // device + name, lower case
    for (const CdPlcTag& p : s_pc.plc_tags)
    {
        inPlc[CrimsonTagRowKey(s_pc.plc_device, p.name)] = true;
    }
    std::vector<TagRowState>             state(rows.size(), TagRowState_Unchanged);
    std::vector<std::string>             finalBase(rows.size());
    std::unordered_map<std::string, i32> finalCount;        // device + base -> count (Crimson rows)
    for (u64 r = 0; r < rows.size(); ++r)
    {
        if (rows[r].group < 0)
        {
            continue;                                       // PLC-only: nothing to rename
        }
        const std::string& nn      = newTags[r];
        bool               changed = !nn.empty() && nn != rows[r].base;
        finalBase[r] = CrimsonTagRowKey(rows[r].deviceName, changed ? nn : rows[r].base);
        finalCount[finalBase[r]]++;
        if (changed)
        {
            if (!TagBaseNameIsValid(rows[r], nn))
            {
                state[r] = TagRowState_Invalid;
            }
            else if (!s_pc.plc_tags.empty() && !inPlc.count(CrimsonTagRowKey(rows[r].deviceName, nn)))
            {
                state[r] = TagRowState_NotInPlc;
            }
            else
            {
                state[r] = TagRowState_Changed;
            }
        }
    }
    i32 changedCount = 0;
    i32 problemCount = 0;
    i32 warnCount    = 0;
    i32 useCount[3]  = {};
    for (u64 r = 0; r < rows.size(); ++r)
    {
        useCount[CrimsonTagRowUse(rows[r])]++;
        if (rows[r].group < 0)
        {
            continue;
        }
        if (finalCount[finalBase[r]] > 1 && state[r] != TagRowState_Invalid)
        {
            state[r] = TagRowState_Duplicate;
        }
        changedCount += state[r] != TagRowState_Unchanged;
        problemCount += state[r] == TagRowState_Invalid || state[r] == TagRowState_Duplicate;
        warnCount    += state[r] == TagRowState_NotInPlc;
    }

    // ---- rows visible after Show + filter (paste follows this order) ---------
    // text filter matches the name, the new name, any member or the description
    std::vector<i32> visible;                               // row indices
    std::vector<i32> editable;                              // visible rows that are in Crimson
    visible.reserve(rows.size());
    const std::string& f = s_pc.tag_filter;
    for (i32 r : s_pc.order)
    {
        CrimsonTagUse use = CrimsonTagRowUse(rows[r]);
        bool shown = s_pc.show == CrimsonTagShow_All ||
                     (s_pc.show == CrimsonTagShow_InCrimson && use != CrimsonTagUse_PlcOnly) ||
                     (s_pc.show == CrimsonTagShow_Used      && use == CrimsonTagUse_Used) ||
                     (s_pc.show == CrimsonTagShow_Unused    && use == CrimsonTagUse_Unused) ||
                     (s_pc.show == CrimsonTagShow_PlcOnly   && use == CrimsonTagUse_PlcOnly);
        if (!shown)
        {
            continue;
        }
        bool hit = f.empty() ||
                   ImStristr(rows[r].base.c_str(), nullptr, f.c_str(), nullptr) ||
                   ImStristr(newTags[r].c_str(), nullptr, f.c_str(), nullptr);
        if (!hit && rows[r].plc >= 0)
        {
            const std::string& d = s_pc.plc_tags[rows[r].plc].description;
            hit = ImStristr(d.c_str(), nullptr, f.c_str(), nullptr) != nullptr;
        }
        if (!hit && rows[r].group >= 0)
        {
            const CdTagGroup& g = groups[rows[r].group];
            for (u64 k = 0; !hit && k < g.tags.size(); ++k)
            {
                hit = ImStristr(ix.tags[g.tags[k]].name.c_str(), nullptr, f.c_str(), nullptr) != nullptr;
            }
        }
        if (hit)
        {
            visible.push_back(r);
            if (rows[r].group >= 0)
            {
                editable.push_back(r);
            }
        }
    }

    // ---- toolbar ---------------------------------------------------------
    const char* showNames[] = { "All tags", "In Crimson", "Used", "Unused", "PLC only" };
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::BeginCombo("##show", showNames[s_pc.show]))
    {
        for (i32 k = 0; k < 5; ++k)
        {
            if (ImGui::Selectable(showNames[k], s_pc.show == k))
            {
                s_pc.show = k;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Used: in Crimson and referenced (%d)\nUnused: in Crimson, nothing references it (%d)\n"
                          "PLC only: in the PLC tag file, not in Crimson (%d)",
                          useCount[CrimsonTagUse_Used], useCount[CrimsonTagUse_Unused], useCount[CrimsonTagUse_PlcOnly]);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    ImguiInputTextDynamicSize("##filter", "Filter tags...", s_pc.tag_filter, 0);
    ImGui::SameLine();
    if (ImGui::Button("Copy current names"))
    {
        std::string clip;                                   // editable rows, one per line
        for (i32 r : editable)
        {
            clip += rows[r].base + "\n";
        }
        ImGui::SetClipboardText(clip.c_str());
        s_pc.tag_status = "Copied " + std::to_string(editable.size()) + " tag names to the clipboard.";
    }
    ImGui::SetItemTooltip("Copy the visible Crimson tag names (one per line) to edit in Excel or a text editor,\n"
                          "then paste the edited list back into the first box. PLC-only rows are skipped.");
    ImGui::SameLine();
    if (ImGui::Button("Fill with current"))
    {
        for (i32 r : editable)
        {
            newTags[r] = rows[r].base;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Clear"))
    {
        for (i32 r : editable)
        {
            newTags[r].clear();
        }
        s_pc.tag_errors.clear();
        s_pc.tag_status.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button(s_pc.sort_by_name ? "Sort: Name" : "Sort: File order"))
    {
        s_pc.sort_by_name = !s_pc.sort_by_name;
        s_pc.order.clear();                                 // re-sorted on the next frame
    }
    ImGui::SetItemTooltip("Toggle between file order and sorted A-Z by tag name.\n"
                          "Pasting follows the order shown.");
    ImGui::SameLine();
    ImGui::BeginDisabled(changedCount == 0 || problemCount > 0 || !s_pc.root);
    bool apply = ImGui::Button("Apply rename");
    ImGui::EndDisabled();
    ImGui::SameLine();
    const std::string savePath = CrimsonModifiedPath(s_pc.source_file);
    ImGui::BeginDisabled(!s_pc.unsaved || !s_pc.root || s_pc.source_file.empty());
    if (ImGui::Button("Save modified file"))
    {
        if (CdSave(s_pc.root, savePath))
        {
            s_pc.unsaved    = false;
            s_pc.tag_status = "Saved " + savePath;
            s_pc.tag_errors.clear();
        }
        else
        {
            s_pc.tag_status = "Could not save " + savePath;
        }
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        if (s_pc.unsaved)
        {
            ImGui::SetTooltip("Write the renamed project to\n%s\n(the original file is not changed)", savePath.c_str());
        }
        else
        {
            ImGui::SetTooltip("Apply a rename first. Saves to\n%s", savePath.c_str());
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%d changed | %d used, %d unused, %d PLC only",
                        changedCount, useCount[CrimsonTagUse_Used], useCount[CrimsonTagUse_Unused],
                        useCount[CrimsonTagUse_PlcOnly]);
    if (problemCount)
    {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%d problem(s)", problemCount);
    }
    if (warnCount)
    {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.9f, 0.7f, 0.25f, 1.0f), "%d new name(s) not in PLC file", warnCount);
    }

    if (apply)
    {
        // every member of every changed base -> one rename pass
        std::unordered_map<std::string, std::string> renames;
        i32 baseCount = 0;
        for (u64 r = 0; r < rows.size(); ++r)
        {
            if (state[r] == TagRowState_Changed || state[r] == TagRowState_NotInPlc)
            {
                std::unordered_map<std::string, std::string> m =
                    CdTagGroupRenames(&ix, &groups[rows[r].group], newTags[r]);
                renames.insert(m.begin(), m.end());
                ++baseCount;
            }
        }
        CdRenameReport rep;
        if (CdTagsRename(s_pc.root, renames, &rep))
        {
            s_pc.tag_status = "Renamed " + std::to_string(baseCount) + " base tags (" +
                              std::to_string(rep.tagsRenamed) + " tags) and " +
                              std::to_string(rep.refsUpdated) + " references in " +
                              std::to_string(rep.sourcesChanged) + " expressions. Click \"Save modified file\" to write it.";
            s_pc.tag_errors.clear();
            s_pc.unsaved = true;                            // enables "Save modified file"
            CdTagIndexBuild(s_pc.root, &s_pc.tags.data);    // names changed -> rebuild
            CdTagGroupsBuild(&s_pc.tags.data, &s_pc.groups);
            newTags.assign(rows.size(), std::string());      // applied: don't carry them over
            CrimsonTagsRowsBuild();
            return;                                         // rows[] was rebuilt
        }
        s_pc.tag_status = "Nothing renamed:";
        s_pc.tag_errors = rep.errors;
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
    if (!ImGui::BeginTable("##crimson_tags", 7, tableFlags, ImVec2(0.0f, -FLT_MIN)))
    {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);                    // header stays visible
    ImGui::TableSetupColumn("#",           ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Status",      ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Current tag", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("New tag",     ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("Type",        ImGuiTableColumnFlags_WidthStretch, 0.45f);
    ImGui::TableSetupColumn("Members",     ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Refs",        ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();

    i32 pasteAt = -1;                                       // editable[] position pasted into
    i32 editPos = -1;                                       // running editable[] position

    ImGuiListClipper clipper;
    clipper.Begin((i32)visible.size());
    while (clipper.Step())
    {
        // editable[] position of the first drawn row
        editPos = -1;
        for (i32 k = 0; k < clipper.DisplayStart; ++k)
        {
            editPos += rows[visible[k]].group >= 0;
        }
        for (i32 vis = clipper.DisplayStart; vis < clipper.DisplayEnd; ++vis)
        {
            const i32            r   = visible[vis];
            const CrimsonTagRow& row = rows[r];
            const bool           inCrimson = row.group >= 0;
            editPos += inCrimson;
            ImGui::TableNextRow();
            ImGui::PushID(r);

            switch (state[r])
            {
                case TagRowState_Changed:
                {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(40, 110, 60, 90));
                } break;
                case TagRowState_NotInPlc:
                {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(150, 110, 30, 100));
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
            ImGui::TextDisabled("%d", r + 1);

            ImGui::TableSetColumnIndex(1);
            CrimsonTagStatusCell(row);

            ImGui::TableSetColumnIndex(2);
            ImGui::AlignTextToFramePadding();
            if (inCrimson)
            {
                ImGui::TextUnformatted(row.base.c_str());
            }
            else
            {
                ImGui::TextDisabled("%s", row.base.c_str());
            }
            if (row.plc >= 0 && !s_pc.plc_tags[row.plc].description.empty() && ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", s_pc.plc_tags[row.plc].description.c_str());
            }

            ImGui::TableSetColumnIndex(3);
            if (inCrimson)
            {
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImguiInputTextDynamicSize("##new", row.base.c_str(), newTags[r], 0);
                if (ImGui::IsItemActive() && ImguiPasteShortcutPressed())
                {
                    const char* clip = ImGui::GetClipboardText();
                    if (clip && (strchr(clip, '\n') || strchr(clip, '\r')))
                    {
                        pasteAt = editPos;                  // handled after the loop
                    }
                }
                if (state[r] == TagRowState_Invalid && ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Base tag name only: letters, digits, _ and : (no '.', '[', ']' or ',').");
                }
                else if (state[r] == TagRowState_Duplicate && ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Another base tag already has (or will get) this name.");
                }
                else if (state[r] == TagRowState_NotInPlc && ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("This name is not in the PLC tag file. The rename is allowed,\n"
                                      "but Crimson will not find the tag unless the PLC has it.");
                }
            }
            else
            {
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("not in Crimson");
            }

            ImGui::TableSetColumnIndex(4);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", CrimsonTagRowType(row).c_str());

            ImGui::TableSetColumnIndex(5);
            ImGui::AlignTextToFramePadding();
            if (!inCrimson || !CdTagGroupIsUdt(&ix, &groups[row.group]))
            {
                ImGui::TextDisabled("-");                   // plain tag / not mapped
            }
            else
            {
                const CdTagGroup& grp = groups[row.group];
                ImGui::TextDisabled("%d", (i32)grp.tags.size());
                if (ImGui::IsItemHovered() && ImGui::BeginTooltip())
                {
                    bool renamed = state[r] == TagRowState_Changed || state[r] == TagRowState_NotInPlc;
                    const std::string& nb = renamed ? newTags[r] : grp.base;
                    for (u64 k : grp.tags)
                    {
                        const std::string& name = ix.tags[k].name;
                        ImGui::Text("%s", (nb + name.substr(grp.base.size())).c_str());
                    }
                    ImGui::EndTooltip();
                }
            }

            ImGui::TableSetColumnIndex(6);
            ImGui::AlignTextToFramePadding();
            if (inCrimson)
            {
                ImGui::TextDisabled("%d", (i32)groups[row.group].refCount);
            }
            else
            {
                ImGui::TextDisabled("-");
            }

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
    // lines go to the next VISIBLE rows that are in Crimson (PLC-only skipped)
    if (pasteAt >= 0)
    {
        std::vector<std::string> lines = TagPasteSplitLines(ImGui::GetClipboardText());
        s_tagPaste        = TagPastePending();
        s_tagPaste.active = true;
        u64 n = 0;
        for (; n < lines.size() && pasteAt + (i32)n < (i32)editable.size(); ++n)
        {
            s_tagPaste.rows.push_back(editable[pasteAt + n]);
            s_tagPaste.lines.push_back(lines[n]);
        }
        ImGui::ClearActiveID();                             // stop editing the pasted-into box
        s_pc.tag_status = "Pasted " + std::to_string(n) + " line(s) starting at " +
                          rows[editable[pasteAt]].base + ".";
        if (n < lines.size())
        {
            s_pc.tag_status += " " + std::to_string(lines.size() - n) + " line(s) did not fit (past the last row).";
        }
    }
}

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
    static Atomic<AsyncStatus> crimson_file_load_status = AsyncStatus_Empty;

#define FILE_TITLE "Crimson Project File"
    if (ImGui::BeginChild(FILE_TITLE, { 0, 90 }, true, section_flags))
    {
        ZoneScopedN(FILE_TITLE);
        ImguiTextCentered(FILE_TITLE);
        ImGui::NewLine();

        std::function<void(void)> func = [&]() {
            ParseCrimsonJob* job = new ParseCrimsonJob();
            job->filepath = data.file;
            job->load_status = &crimson_file_load_status;
            Threading::GetInstance().SubmitJob(job);
            };

        std::string filters[] = { "cd32" };
        ImguiFilePath("Crimson .cd32 File", "Please select the Crimson project", &data.file, SysFileNavigationFlags_OnlyFiles, func, CreateArrayView(filters));
    }
    ImGui::EndChild();

    //if (FlagIntersects(s_pc.tags.state, AsyncStatus_Completed))
    {
#define TAGADD_TITLE "Crimson Tags"
        if (ImGui::BeginChild(TAGADD_TITLE, { 0, 0 }, true, section_flags))
        {
            ZoneScopedN(TAGADD_TITLE);
            ImguiTextCentered(TAGADD_TITLE);
            ImGui::NewLine();
            
            switch (crimson_file_load_status)
            {
            case AsyncStatus_Empty:         break;
            case AsyncStatus_Fetching: 
                ImGui::ProgressBar(-1.0f * (float)ImGui::GetTime(), ImVec2(-FLT_MIN, 50), "Loading Crimson File");
                break;

            case AsyncStatus_FetchedSuccess:[[fallthrough]];
            case AsyncStatus_FetchedFailed: [[fallthrough]];
            case AsyncStatus_Completed:     [[fallthrough]];
            default:
                CrimsonTagsPanel();
                break;
            }
        }
        ImGui::EndChild();          // always, even when BeginChild() returns false
    }
}
