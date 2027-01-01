# mopt.py: ctypes binding of the meshoptimizer calls the decimator uses ($FNV_MESHOPT_LIB, else lib/libmeshopt.so here;
# a shared build of dl/meshoptimizer/src, MIT: build.sh makes it).
import ctypes, os, array
L = ctypes.CDLL(os.environ.get('FNV_MESHOPT_LIB') or os.path.join(os.path.dirname(os.path.abspath(__file__)), 'lib/libmeshopt.so'))
P = ctypes.c_void_p; S = ctypes.c_size_t; F = ctypes.c_float; U = ctypes.c_uint
L.meshopt_simplify.restype = S
L.meshopt_simplify.argtypes = [P, P, S, P, S, S, S, F, U, P]
L.meshopt_simplifyWithAttributes.restype = S
L.meshopt_simplifyWithAttributes.argtypes = [P, P, S, P, S, S, P, S, P, S, P, S, F, U, P]
L.meshopt_simplifyScale.restype = F
L.meshopt_simplifyScale.argtypes = [P, S, S]
L.meshopt_optimizeVertexCache.restype = None
L.meshopt_optimizeVertexCache.argtypes = [P, P, S, S]
L.meshopt_optimizeVertexFetchRemap.restype = S
L.meshopt_optimizeVertexFetchRemap.argtypes = [P, P, S, S]
LOCK_BORDER, SPARSE, ERR_ABS, PRUNE, REGULARIZE, PERMISSIVE = 1, 2, 4, 8, 16, 32
def buf(a): return ctypes.cast(a.buffer_info()[0], P) if len(a) else None
def simplify(idx, pos, nv, target, err, opts):
    out = array.array('I', bytes(4 * len(idx))); e = F(0)
    n = L.meshopt_simplify(buf(out), buf(idx), len(idx), buf(pos), nv, 12, target, err, opts, ctypes.byref(e))
    return out[:n], e.value
def simplify_attr(idx, pos, nv, attrs, nattr, weights, lock, target, err, opts):
    out = array.array('I', bytes(4 * len(idx))); e = F(0); w = (F * nattr)(*weights)
    lk = (ctypes.c_ubyte * nv)(*lock) if lock is not None else None
    n = L.meshopt_simplifyWithAttributes(buf(out), buf(idx), len(idx), buf(pos), nv, 12, buf(attrs), 4 * nattr, w, nattr, lk, target, err, opts, ctypes.byref(e))
    return out[:n], e.value
def vcache(idx, nv):
    out = array.array('I', bytes(4 * len(idx))); L.meshopt_optimizeVertexCache(buf(out), buf(idx), len(idx), nv); return out
def fetch_remap(idx, nv):
    rm = array.array('I', bytes(4 * nv)); n = L.meshopt_optimizeVertexFetchRemap(buf(rm), buf(idx), len(idx), nv); return rm, n
