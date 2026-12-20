/* CoCreateFreeThreadedMarshaler(IUnknown *outer, IUnknown **marshal): the free-threaded marshaler, an aggregatable
 * object exposing IMarshal. Objects aggregate it to say "use me directly from any apartment". Beer keeps every COM
 * object in-process and never marshals between apartments, so the IMarshal methods only report and refuse; what
 * matters is that the object exists and follows the aggregation rules (the inner IUnknown is returned, IMarshal
 * delegates its IUnknown to the outer object). */
typedef struct BeerFtm {
    const u64 *unk_vtbl;          /* nondelegating IUnknown (what CoCreateFreeThreadedMarshaler returns) */
    const u64 *marshal_vtbl;      /* IMarshal, delegating IUnknown */
    _Atomic u32 refs;
    void *outer;                  /* controlling IUnknown (the inner IUnknown itself when not aggregated) */
} BeerFtm;

static const u8 g_ftm_iid_unknown[16] = { 0,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
static const u8 g_ftm_iid_marshal[16] = { 3,0,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };

typedef u64 (__attribute__((ms_abi)) *BeerFtmUnkFn)(void *self);
typedef u64 (__attribute__((ms_abi)) *BeerFtmQiFn)(void *self, const u8 *iid, void **out);
static inline u64 beer_ftm_outer_call(void *obj, int slot) { return ((BeerFtmUnkFn)(uintptr_t)(*(u64 **)obj)[slot])(obj); }

static BeerFtm *beer_ftm_from_marshal(void *iface) { return (BeerFtm *)((u8 *)iface - offsetof(BeerFtm, marshal_vtbl)); }

static u64 __attribute__((ms_abi)) beer_ftm_unk_addref(BeerFtm *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) beer_ftm_unk_release(BeerFtm *self)
{
    const u32 left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) free(self);
    return left;
}
static u64 __attribute__((ms_abi)) beer_ftm_unk_qi(BeerFtm *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    if (!memcmp(iid, g_ftm_iid_unknown, 16)) { *out = self; beer_ftm_unk_addref(self); return 0; }
    if (!memcmp(iid, g_ftm_iid_marshal, 16)) { *out = &self->marshal_vtbl; beer_ftm_outer_call(self->outer, 1); return 0; }
    return 0x80004002u;
}

static u64 __attribute__((ms_abi)) beer_ftm_m_qi(void *iface, const u8 *iid, void **out)
{
    void *outer = beer_ftm_from_marshal(iface)->outer;
    return ((BeerFtmQiFn)(uintptr_t)(*(u64 **)outer)[0])(outer, iid, out);
}
static u64 __attribute__((ms_abi)) beer_ftm_m_addref(void *iface) { return beer_ftm_outer_call(beer_ftm_from_marshal(iface)->outer, 1); }
static u64 __attribute__((ms_abi)) beer_ftm_m_release(void *iface) { return beer_ftm_outer_call(beer_ftm_from_marshal(iface)->outer, 2); }
/* GetUnmarshalClass, GetMarshalSizeMax, MarshalInterface, UnmarshalInterface, ReleaseMarshalData: no cross-apartment
 * marshalling exists in Beer, so a call means a code path nobody has seen yet; say so and refuse. */
static u64 __attribute__((ms_abi)) beer_ftm_m_unsupported(void *iface)
{
    (void)iface;
    fprintf(stderr, "[COM] free-threaded marshaler: IMarshal method called (cross-apartment marshalling is not supported)\n");
    return 0x80004001u;
}
static u64 __attribute__((ms_abi)) beer_ftm_m_disconnect(void *iface, u32 reserved) { (void)iface; (void)reserved; return 0; }

static const u64 g_ftm_unk_vtbl[3] = {
    (u64)(uintptr_t)beer_ftm_unk_qi, (u64)(uintptr_t)beer_ftm_unk_addref, (u64)(uintptr_t)beer_ftm_unk_release,
};
static const u64 g_ftm_marshal_vtbl[9] = {
    (u64)(uintptr_t)beer_ftm_m_qi, (u64)(uintptr_t)beer_ftm_m_addref, (u64)(uintptr_t)beer_ftm_m_release,
    (u64)(uintptr_t)beer_ftm_m_unsupported, (u64)(uintptr_t)beer_ftm_m_unsupported, (u64)(uintptr_t)beer_ftm_m_unsupported,
    (u64)(uintptr_t)beer_ftm_m_unsupported, (u64)(uintptr_t)beer_ftm_m_unsupported, (u64)(uintptr_t)beer_ftm_m_disconnect,
};

static u64 __attribute__((ms_abi)) beer_CoCreateFreeThreadedMarshaler(void *outer, void **marshal)
{
    if (!marshal) return 0x80070057u;
    *marshal = NULL;
    BeerFtm *ftm = calloc(1, sizeof(*ftm));
    if (!ftm) return 0x8007000Eu;
    ftm->unk_vtbl = g_ftm_unk_vtbl;
    ftm->marshal_vtbl = g_ftm_marshal_vtbl;
    ftm->refs = 1;
    ftm->outer = outer ? outer : (void *)ftm;
    *marshal = ftm;
    return 0;
}

/* RoGetAgileReference(AgileReferenceOptions options, REFIID riid, IUnknown *object, IAgileReference **out).
 * An agile reference lets another apartment get the object back. Beer has no apartments: the reference holds the
 * object and IAgileReference::Resolve(iid, out) is QueryInterface on it. The reference takes riid from the object
 * up front, as Windows does, so an object that does not implement riid fails here and not at Resolve. */
typedef struct BeerAgileRef {
    const u64 *vtbl;
    _Atomic u32 refs;
    void *object;                 /* the riid interface, one reference held */
} BeerAgileRef;
static const u8 g_iid_agile_reference[16] = { 0x43,0x6a,0x3f,0xc0, 0xa4,0x65, 0x18,0x98, 0x98,0x7e,0xe0,0xb8,0x10,0xd2,0xa6,0xf2 };
static u64 __attribute__((ms_abi)) beer_agile_qi(BeerAgileRef *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid) return 0x80070057u;
    if (memcmp(iid, g_ftm_iid_unknown, 16) && memcmp(iid, g_iid_agile_reference, 16)) return 0x80004002u;
    atomic_fetch_add(&self->refs, 1);
    *out = self;
    return 0;
}
static u64 __attribute__((ms_abi)) beer_agile_addref(BeerAgileRef *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) beer_agile_release(BeerAgileRef *self)
{
    const u32 left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) { beer_ftm_outer_call(self->object, 2); free(self); }
    return left;
}
static u64 __attribute__((ms_abi)) beer_agile_resolve(BeerAgileRef *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    return ((BeerFtmQiFn)(uintptr_t)(*(u64 **)self->object)[0])(self->object, iid, out);
}
static const u64 g_agile_vtbl[4] = {
    (u64)(uintptr_t)beer_agile_qi, (u64)(uintptr_t)beer_agile_addref, (u64)(uintptr_t)beer_agile_release,
    (u64)(uintptr_t)beer_agile_resolve,
};
static u64 __attribute__((ms_abi)) beer_RoGetAgileReference(u32 options, const u8 *iid, void *object, void **out)
{
    (void)options;   /* AGILEREFERENCE_DEFAULT / DELAYEDMARSHAL: the same thing without marshalling */
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid || !object) return 0x80070057u;
    void *iface = NULL;
    const u64 hr = ((BeerFtmQiFn)(uintptr_t)(*(u64 **)object)[0])(object, iid, &iface);
    if (hr) return hr;
    BeerAgileRef *ref = calloc(1, sizeof(*ref));
    if (!ref) { beer_ftm_outer_call(iface, 2); return 0x8007000Eu; }
    ref->vtbl = g_agile_vtbl;
    ref->refs = 1;
    ref->object = iface;
    *out = ref;
    return 0;
}

/* Apartment bookkeeping. The thread's model is what CoInitializeEx/RoInitialize recorded (t_apartment_model, 2 = STA);
 * a thread that initialized nothing is in the implicit MTA, as on Windows once any MTA exists (Beer's objects are all
 * free-threaded, so one always does). Keeping the MTA alive needs no work: the usage cookie is only a token. */
static u64 __attribute__((ms_abi)) beer_CoGetApartmentType(u32 *type, u32 *qualifier)
{
    if (!type || !qualifier) return 0x80070057u;
    if (t_apartment_refs) {
        *type = t_apartment_model == 2 ? 0 /* APTTYPE_STA */ : 1 /* APTTYPE_MTA */;
        *qualifier = 0;             /* APTTYPEQUALIFIER_NONE */
    } else {
        *type = 1;                  /* APTTYPE_MTA */
        *qualifier = 1;             /* APTTYPEQUALIFIER_IMPLICIT_MTA */
    }
    return 0;
}
static u64 __attribute__((ms_abi)) beer_CoIncrementMTAUsage(u64 *cookie)
{
    static _Atomic u64 next = 1;
    if (!cookie) return 0x80070057u;
    *cookie = atomic_fetch_add(&next, 1);
    return 0;
}
static u64 __attribute__((ms_abi)) beer_CoDecrementMTAUsage(u64 cookie) { return cookie ? 0 : 0x80070057u; }

/* CLSID_GlobalOptions {0000034B-...-46} / IGlobalOptions {0000015B-...-46}: process-wide COM options
 * (exception handling, RO_SETTINGS, ...). Set stores the value, Query returns it; Beer's COM behaviour does not
 * depend on them. Properties 1..7 are defined (COMGLB_*); the defaults are 0 as on Windows. */
static _Atomic u64 g_com_global_options[8];
static const u8 g_clsid_global_options[16] = { 0x4b,3,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
static const u8 g_iid_global_options[16] = { 0x5b,1,0,0, 0,0, 0,0, 0xc0,0,0,0,0,0,0,0x46 };
typedef struct { const u64 *vtbl; _Atomic u32 refs; } BeerGlobalOptions;
static u64 __attribute__((ms_abi)) beer_globalopt_qi(BeerGlobalOptions *self, const u8 *iid, void **out)
{
    if (!out) return 0x80004003u;
    *out = NULL;
    if (!iid || (memcmp(iid, g_ftm_iid_unknown, 16) && memcmp(iid, g_iid_global_options, 16))) return 0x80004002u;
    atomic_fetch_add(&self->refs, 1);
    *out = self;
    return 0;
}
static u64 __attribute__((ms_abi)) beer_globalopt_addref(BeerGlobalOptions *self) { return atomic_fetch_add(&self->refs, 1) + 1; }
static u64 __attribute__((ms_abi)) beer_globalopt_release(BeerGlobalOptions *self)
{
    const u32 left = atomic_fetch_sub(&self->refs, 1) - 1;
    if (!left) free(self);
    return left;
}
static u64 __attribute__((ms_abi)) beer_globalopt_set(BeerGlobalOptions *self, u32 property, u64 value)
{
    (void)self;
    if (property < 1 || property > 7) return 0x80070057u;
    atomic_store(&g_com_global_options[property], value);
    return 0;
}
static u64 __attribute__((ms_abi)) beer_globalopt_query(BeerGlobalOptions *self, u32 property, u64 *value)
{
    (void)self;
    if (!value || property < 1 || property > 7) return 0x80070057u;
    *value = atomic_load(&g_com_global_options[property]);
    return 0;
}
static const u64 g_globalopt_vtbl[5] = {
    (u64)(uintptr_t)beer_globalopt_qi, (u64)(uintptr_t)beer_globalopt_addref, (u64)(uintptr_t)beer_globalopt_release,
    (u64)(uintptr_t)beer_globalopt_set, (u64)(uintptr_t)beer_globalopt_query,
};
static int beer_global_options_create(const u8 *clsid, const u8 *iid, void **out, u64 *hr)
{
    if (!clsid || memcmp(clsid, g_clsid_global_options, 16)) return 0;
    BeerGlobalOptions *o = calloc(1, sizeof(*o));
    if (!o) { *hr = 0x8007000Eu; return 1; }
    o->vtbl = g_globalopt_vtbl;
    o->refs = 1;
    *hr = beer_globalopt_qi(o, iid, out);
    beer_globalopt_release(o);
    return 1;
}
