// NOTE: second unity TU; these collide on static symbol names with the files in 3rdPartyTU.cpp
#include <rgbcx.cpp>

#include <meshletcodec.cpp>
#include <partition.cpp>
#include <simplifier.cpp>
#include <spatialorder.cpp>
#include <vcacheoptimizer.cpp>

#define ZXC_ONLY_DEFAULT
#include <zxc_common.c>
#include <zxc_pivco_tables.c>
#include <zxc_dict.c>

static int64_t zxc_dctx_probe( zxc_dctx*, const uint8_t*, size_t, const zxc_dparams_t* );
static int64_t zxc_dctx_probe( zxc_dctx* pCtx, const void* pSrc, size_t srcSize, const zxc_dparams_t* pOpts )
{
    return zxc_dctx_probe( pCtx, ( const uint8_t* ) pSrc, srcSize, pOpts );
}
#include <zxc_dispatch.c>

#define ZXC_FUNCTION_SUFFIX _default
#include <zxc_huffman.c>
#include <zxc_compress.c>
#include <zxc_decompress.c>