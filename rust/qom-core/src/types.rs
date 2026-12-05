// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Types and their classes.
//!
//! A type is described once by a [`TypeDesc`], which lives as long as the
//! program.  Its class is allocated and initialized when it is first needed:
//! the class of the parent is copied into it, then every interface gets a
//! class of its own, then the `class_base_init` of each ancestor runs,
//! nearest first, and finally the type's `class_init`.

use std::{
    alloc::{alloc_zeroed, Layout},
    collections::HashMap,
    ffi::{c_char, c_void, CStr, CString},
    mem::size_of,
    ptr,
    sync::{
        atomic::{AtomicBool, AtomicPtr, Ordering},
        Condvar, LazyLock, Mutex, OnceLock, RwLock,
    },
    thread::{self, ThreadId},
};

use crate::{
    property::PropertyTable,
    sys::{
        self, cstr, fatal, ClassInitFn, InstanceAllocFn, InstanceFn, InstanceFreeFn,
        InterfaceClass, Object, ObjectClass, TypeImpl, TypeInfo,
    },
};

pub const TYPE_OBJECT: &CStr = c"object";
pub const TYPE_INTERFACE: &CStr = c"interface";
pub const TYPE_CONTAINER: &CStr = c"container";

/// Everything known about a type.
pub struct TypeDesc {
    name: CString,
    parent_name: Option<CString>,
    parent: OnceLock<&'static TypeDesc>,

    class_size: usize,
    instance_size: usize,
    instance_align: usize,

    class_init: Option<ClassInitFn>,
    class_base_init: Option<ClassInitFn>,
    class_data: *const c_void,

    /// Allocation and deallocation for instances of types registered from
    /// Rust.  C types use the glib allocator.
    pub(crate) instance_alloc: Option<InstanceAllocFn>,
    pub(crate) instance_free: Option<InstanceFreeFn>,

    pub(crate) instance_init: Option<InstanceFn>,
    pub(crate) instance_post_init: Option<InstanceFn>,
    pub(crate) instance_finalize: Option<InstanceFn>,

    abstract_: bool,
    secure: bool,

    interface_names: Vec<CString>,

    /// Set as soon as initialization starts, like `TypeImpl::class`.
    class: AtomicPtr<ObjectClass>,
    /// The classes of the interfaces this type implements, one per
    /// interface, of types named `<type>::<interface>`.
    interfaces: OnceLock<Box<[*mut ObjectClass]>>,
}

// SAFETY: the raw pointers are class_data, which C treats as shared
// constant data, and classes, which live forever.
unsafe impl Send for TypeDesc {}
unsafe impl Sync for TypeDesc {}

struct Registry {
    types: RwLock<HashMap<CString, &'static TypeDesc>>,
    enumerating: AtomicBool,
}

static REGISTRY: LazyLock<Registry> = LazyLock::new(|| Registry {
    types: RwLock::new(HashMap::new()),
    enumerating: AtomicBool::new(false),
});

/// The built-in types, registered before any other.
static BUILTINS: LazyLock<(&'static TypeDesc, &'static TypeDesc, &'static TypeDesc)> =
    LazyLock::new(|| {
        let interface = TypeInfo {
            name: TYPE_INTERFACE.as_ptr(),
            class_size: size_of::<InterfaceClass>(),
            abstract_: true,
            ..TypeInfo::default()
        };
        let object = TypeInfo {
            name: TYPE_OBJECT.as_ptr(),
            instance_size: size_of::<Object>(),
            class_init: Some(crate::object::object_class_init),
            abstract_: true,
            ..TypeInfo::default()
        };
        let container = TypeInfo {
            name: TYPE_CONTAINER.as_ptr(),
            parent: TYPE_OBJECT.as_ptr(),
            ..TypeInfo::default()
        };
        // SAFETY: the infos are valid
        unsafe {
            (
                register_internal(&interface, None, None).unwrap(),
                register_internal(&object, None, None).unwrap(),
                register_internal(&container, None, None).unwrap(),
            )
        }
    });

fn type_interface() -> &'static TypeDesc {
    BUILTINS.0
}

fn name_is_valid(name: &CStr) -> bool {
    let b = name.to_bytes();
    assert!(b.len() > 1);
    // Names may start with a digit other than '0', as in C.
    if !b[0].is_ascii_alphanumeric() || b[0] == b'0' {
        return false;
    }
    b.iter()
        .all(|&c| c.is_ascii_alphanumeric() || c == b'-' || c == b'_' || c == b'.')
}

impl TypeDesc {
    /// # Safety
    ///
    /// The pointers in `info` must be valid.
    unsafe fn new(
        info: &TypeInfo,
        instance_alloc: Option<InstanceAllocFn>,
        instance_free: Option<InstanceFreeFn>,
    ) -> TypeDesc {
        assert!(!info.name.is_null());
        // SAFETY: valid C strings, per the contract
        let name = unsafe { cstr(info.name) }.to_owned();
        let parent_name = (!info.parent.is_null()).then(|| unsafe { cstr(info.parent) }.to_owned());
        let mut interface_names = Vec::new();
        if !info.interfaces.is_null() {
            let mut p = info.interfaces;
            // SAFETY: the array ends with an entry whose type is NULL
            unsafe {
                while !(*p).type_.is_null() {
                    interface_names.push(cstr((*p).type_).to_owned());
                    p = p.add(1);
                }
            }
        }
        TypeDesc {
            name,
            parent_name,
            parent: OnceLock::new(),
            class_size: info.class_size,
            instance_size: info.instance_size,
            instance_align: info.instance_align,
            class_init: info.class_init,
            class_base_init: info.class_base_init,
            class_data: info.class_data,
            instance_alloc,
            instance_free,
            instance_init: info.instance_init,
            instance_post_init: info.instance_post_init,
            instance_finalize: info.instance_finalize,
            abstract_: info.abstract_,
            secure: info.secure,
            interface_names,
            class: AtomicPtr::new(ptr::null_mut()),
            interfaces: OnceLock::new(),
        }
    }

    pub fn name(&self) -> &CStr {
        &self.name
    }

    pub fn is_secure(&self) -> bool {
        self.secure
    }

    /// The parent type; aborts if it was never registered.
    pub fn parent(&self) -> Option<&'static TypeDesc> {
        let parent_name = self.parent_name.as_ref()?;
        Some(*self.parent.get_or_init(|| {
            lookup(parent_name).unwrap_or_else(|| {
                fatal(&format!(
                    "Type '{}' is missing its parent '{}'",
                    self.name.to_string_lossy(),
                    parent_name.to_string_lossy()
                ))
            })
        }))
    }

    /// The ancestors of the type, starting with the type itself.
    pub fn ancestors(&'static self) -> impl Iterator<Item = &'static TypeDesc> {
        std::iter::successors(Some(self), |t| t.parent())
    }

    pub fn class_size(&self) -> usize {
        match (self.class_size, self.parent()) {
            (0, Some(p)) => p.class_size(),
            (0, None) => size_of::<ObjectClass>(),
            (s, _) => s,
        }
    }

    pub fn instance_size(&self) -> usize {
        match (self.instance_size, self.parent()) {
            (0, Some(p)) => p.instance_size(),
            (s, _) => s,
        }
    }

    pub fn instance_align(&self) -> usize {
        match (self.instance_align, self.parent()) {
            (0, Some(p)) => p.instance_align(),
            (a, _) => a,
        }
    }

    /// Any type without instances, including every interface, is abstract.
    pub fn is_abstract(&self) -> bool {
        self.abstract_ || self.instance_size() == 0
    }

    /// Whether `ancestor` is this type or one of its ancestors.
    pub fn is_a(&'static self, ancestor: &TypeDesc) -> bool {
        self.ancestors().any(|t| ptr::eq(t, ancestor))
    }

    /// The classes of the interfaces the type implements; empty until the
    /// class is initialized.
    pub fn interfaces(&self) -> &[*mut ObjectClass] {
        self.interfaces.get().map_or(&[], |b| b)
    }

    /// The class of the type, initialized on first use.
    pub fn class(&'static self) -> *mut ObjectClass {
        let class = self.class.load(Ordering::Acquire);
        if !class.is_null() {
            return class;
        }
        self.initialize()
    }

    pub fn as_type_impl(&'static self) -> *mut TypeImpl {
        ptr::from_ref(self).cast_mut().cast()
    }

    /// Initialize the class, as `type_initialize` does.  Reentrant: a
    /// `class_init` may look up its own class, and gets it half-initialized.
    fn initialize(&'static self) -> *mut ObjectClass {
        let _guard = INIT_LOCK.lock();
        let existing = self.class.load(Ordering::Acquire);
        if !existing.is_null() {
            return existing;
        }

        let class_size = self.class_size();
        let instance_size = self.instance_size();
        if self.is_a(type_interface()) {
            assert!(instance_size == 0);
            assert!(self.is_abstract());
            assert!(self.instance_init.is_none());
            assert!(self.instance_post_init.is_none());
            assert!(self.instance_finalize.is_none());
            assert!(self.interface_names.is_empty());
        }

        let layout = Layout::from_size_align(class_size, 16).unwrap();
        // SAFETY: class_size is at least sizeof(ObjectClass)
        let class = unsafe { alloc_zeroed(layout) }.cast::<ObjectClass>();
        assert!(!class.is_null());
        self.class.store(class, Ordering::Release);

        let mut interfaces = Vec::new();
        if let Some(parent) = self.parent() {
            let parent_class = parent.class();
            assert!(parent.class_size() <= class_size);
            assert!(parent.instance_size() <= instance_size);
            // SAFETY: both are valid for parent.class_size() bytes
            unsafe {
                ptr::copy_nonoverlapping(
                    parent_class.cast::<u8>(),
                    class.cast::<u8>(),
                    parent.class_size(),
                );
                (*class).interfaces = ptr::null_mut();
            }

            for &iface in parent.interfaces() {
                // SAFETY: interface classes are InterfaceClass
                let (iface_type, iface_impl) =
                    unsafe { (type_of_iface(iface.cast()), type_of(iface)) };
                interfaces.push(self.initialize_interface(iface_type, iface_impl));
            }

            for name in &self.interface_names {
                let Some(t) = lookup(name) else {
                    fatal(&format!(
                        "missing interface '{}' for object '{}'",
                        name.to_string_lossy(),
                        parent.name.to_string_lossy()
                    ));
                };
                // SAFETY: classes in the list are initialized
                if interfaces.iter().any(|&c| unsafe { type_of(c) }.is_a(t)) {
                    continue;
                }
                interfaces.push(self.initialize_interface(t, t));
            }
        }
        self.interfaces
            .set(interfaces.into_boxed_slice())
            .unwrap_or_else(|_| unreachable!());

        // SAFETY: class is valid, and lives forever like the table
        unsafe {
            (*class).properties = PropertyTable::new_raw();
            (*class).type_ = self.as_type_impl();
        }

        let mut parent = self.parent();
        while let Some(p) = parent {
            if let Some(base_init) = p.class_base_init {
                // SAFETY: C callback with the class being initialized
                unsafe {
                    base_init(class, self.class_data);
                }
            }
            parent = p.parent();
        }
        if let Some(class_init) = self.class_init {
            // SAFETY: as above
            unsafe {
                class_init(class, self.class_data);
            }
        }
        class
    }

    /// The class of interface `iface` for this type, of a new abstract
    /// type named `<type>::<interface>` whose parent is `parent`.
    fn initialize_interface(
        &'static self,
        iface: &'static TypeDesc,
        parent: &'static TypeDesc,
    ) -> *mut ObjectClass {
        let mut name = self.name.as_bytes().to_vec();
        name.extend_from_slice(b"::");
        name.extend_from_slice(iface.name.as_bytes());
        let name = CString::new(name).unwrap();
        let info = TypeInfo {
            name: name.as_ptr(),
            parent: parent.name.as_ptr(),
            abstract_: true,
            ..TypeInfo::default()
        };
        // SAFETY: info is valid
        let desc = unsafe { TypeDesc::new(&info, None, None) };
        desc.parent.set(parent).unwrap_or_else(|_| unreachable!());
        let desc: &'static TypeDesc = Box::leak(Box::new(desc));
        let class = desc.class();
        // SAFETY: the type descends from TYPE_INTERFACE
        unsafe {
            (*class.cast::<InterfaceClass>()).interface_type = iface.as_type_impl();
        }
        class
    }
}

/// The type of a class.
///
/// # Safety
///
/// `class` must be a class created by this crate.
pub unsafe fn type_of(class: *const ObjectClass) -> &'static TypeDesc {
    unsafe { &*(*class).type_.cast::<TypeDesc>() }
}

/// The interface an interface class belongs to.
///
/// # Safety
///
/// `class` must be the class of an interface implementation.
unsafe fn type_of_iface(class: *const InterfaceClass) -> &'static TypeDesc {
    unsafe { &*(*class).interface_type.cast::<TypeDesc>() }
}

/// The type of an object.
///
/// # Safety
///
/// `obj` must be an initialized object.
pub unsafe fn type_of_object(obj: *const Object) -> &'static TypeDesc {
    unsafe { type_of((*obj).class) }
}

/// Look up a registered type by name, without loading modules.
pub fn lookup(name: &CStr) -> Option<&'static TypeDesc> {
    LazyLock::force(&BUILTINS);
    REGISTRY.types.read().unwrap().get(name).copied()
}

/// Look up a type, loading the module that provides it if needed.
///
/// # Safety
///
/// `errp` must be valid for `error_setg`.
pub unsafe fn lookup_or_load(name: &CStr, errp: *mut *mut sys::Error) -> Option<&'static TypeDesc> {
    if let Some(t) = lookup(name) {
        return Some(t);
    }
    // SAFETY: as per the contract
    let rv = unsafe { util_sys::module_load_qom(name.as_ptr(), errp) };
    if rv <= 0 {
        let prefix = format!(
            "could not load a module for type '{}'",
            name.to_string_lossy()
        );
        let prefix = CString::new(prefix).unwrap();
        // SAFETY: errp is valid
        unsafe {
            util_sys::error_prepend(errp, c"%s".as_ptr(), prefix.as_ptr());
        }
        return None;
    }
    let t = lookup(name);
    if t.is_none() {
        // SAFETY: errp is valid
        unsafe {
            sys::error_setg(errp, &format!("unknown type '{}'", name.to_string_lossy()));
        }
    }
    t
}

/// # Safety
///
/// The pointers in `info` must be valid.
unsafe fn register_internal(
    info: &TypeInfo,
    instance_alloc: Option<InstanceAllocFn>,
    instance_free: Option<InstanceFreeFn>,
) -> Option<&'static TypeDesc> {
    // SAFETY: as per the contract
    let name = unsafe { cstr(info.name) };
    if !name_is_valid(name) {
        fatal(&format!(
            "Registering '{}' with illegal type name",
            name.to_string_lossy()
        ));
    }
    if let Some(is_available) = info.is_available {
        // SAFETY: C callback
        if !unsafe { is_available() } {
            return None;
        }
    }

    // SAFETY: as per the contract
    let desc = unsafe { TypeDesc::new(info, instance_alloc, instance_free) };
    assert!(!REGISTRY.enumerating.load(Ordering::Relaxed));
    let desc: &'static TypeDesc = Box::leak(Box::new(desc));
    let old = REGISTRY
        .types
        .write()
        .unwrap()
        .insert(desc.name.clone(), desc);
    if old.is_some() {
        fatal(&format!(
            "Registering `{}' which already exists",
            name.to_string_lossy()
        ));
    }
    Some(desc)
}

/// Register a type, like `type_register_static`.  Returns `None` if the
/// type is not available.
///
/// # Safety
///
/// The pointers in `info`, and `class_data`, must be valid for the
/// lifetime of the program.
pub unsafe fn register(info: &TypeInfo) -> Option<&'static TypeDesc> {
    unsafe { register_with_allocator(info, None, None) }
}

/// Register a type whose instances are allocated and freed by Rust.
///
/// # Safety
///
/// As for [`register`]; `alloc` must return memory aligned for the type and
/// `free` must accept pointers returned by `alloc`.
pub unsafe fn register_with_allocator(
    info: &TypeInfo,
    instance_alloc: Option<InstanceAllocFn>,
    instance_free: Option<InstanceFreeFn>,
) -> Option<&'static TypeDesc> {
    assert!(instance_alloc.is_some() == instance_free.is_some());
    LazyLock::force(&BUILTINS);
    assert!(!info.parent.is_null());
    // SAFETY: as per the contract
    unsafe { register_internal(info, instance_alloc, instance_free) }
}

/// Call `f` for the class of every registered type, initializing it.
/// Types cannot be registered meanwhile.
pub fn foreach_class(
    implements: Option<&CStr>,
    include_abstract: bool,
    mut f: impl FnMut(*mut ObjectClass),
) {
    LazyLock::force(&BUILTINS);
    let types: Vec<&'static TypeDesc> = REGISTRY.types.read().unwrap().values().copied().collect();
    REGISTRY.enumerating.store(true, Ordering::Relaxed);
    for t in types {
        let class = t.class();
        if !include_abstract && t.is_abstract() {
            continue;
        }
        // SAFETY: class is valid
        if let Some(name) = implements {
            if unsafe { crate::cast::class_dynamic_cast(class, name.as_ptr()) }.is_null() {
                continue;
            }
        }
        f(class);
    }
    REGISTRY.enumerating.store(false, Ordering::Relaxed);
}

/// The class of the parent type, initialized on first use.
///
/// # Safety
///
/// `class` must be a class created by this crate.
pub unsafe fn class_parent(class: *const ObjectClass) -> *mut ObjectClass {
    match unsafe { type_of(class) }.parent() {
        Some(p) => p.class(),
        None => ptr::null_mut(),
    }
}

/// The class named `name`, initialized on first use; NULL if there is none.
pub fn class_by_name(name: &CStr) -> *mut ObjectClass {
    lookup(name).map_or(ptr::null_mut(), TypeDesc::class)
}

/// The name of the type of `class`, as a C string that lives forever.
///
/// # Safety
///
/// `class` must be a class created by this crate.
pub unsafe fn class_name(class: *const ObjectClass) -> *const c_char {
    unsafe { type_of(class) }.name.as_ptr()
}

/// Serializes class initialization while letting the initializing thread
/// reenter, as `class_init` callbacks look up other classes.
struct ReentrantLock {
    state: Mutex<(Option<ThreadId>, usize)>,
    cond: Condvar,
}

struct ReentrantGuard<'a>(&'a ReentrantLock);

#[allow(clippy::significant_drop_tightening)]
impl ReentrantLock {
    fn lock(&self) -> ReentrantGuard<'_> {
        let me = thread::current().id();
        let mut state = self.state.lock().unwrap();
        loop {
            match state.0 {
                None => {
                    *state = (Some(me), 1);
                    break;
                }
                Some(owner) if owner == me => {
                    state.1 += 1;
                    break;
                }
                Some(_) => state = self.cond.wait(state).unwrap(),
            }
        }
        ReentrantGuard(self)
    }
}

#[allow(clippy::significant_drop_tightening)]
impl Drop for ReentrantGuard<'_> {
    fn drop(&mut self) {
        let mut state = self.0.state.lock().unwrap();
        state.1 -= 1;
        if state.1 == 0 {
            state.0 = None;
            self.0.cond.notify_one();
        }
    }
}

static INIT_LOCK: ReentrantLock = ReentrantLock {
    state: Mutex::new((None, 0)),
    cond: Condvar::new(),
};
