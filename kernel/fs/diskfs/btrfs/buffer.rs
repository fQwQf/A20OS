//! Fallible storage backed by A20OS kmalloc. No global Rust allocator is
//! needed in either the freestanding kernel or the native filesystem service.
use super::{Result, ENOMEM};
use core::{
    mem,
    ops::{Deref, DerefMut},
    ptr::{self, NonNull},
    slice,
};

extern "C" {
    fn kmalloc(size: usize) -> *mut u8;
    fn kfree(ptr: *mut u8);
}

pub struct List<T> {
    ptr: NonNull<T>,
    len: usize,
    cap: usize,
}

impl<T> List<T> {
    pub fn new() -> Self {
        Self {
            ptr: NonNull::dangling(),
            len: 0,
            cap: 0,
        }
    }
    pub(super) fn reserve(&mut self, want: usize) -> Result<()> {
        if want <= self.cap {
            return Ok(());
        }
        let cap = want.max(self.cap.saturating_mul(2)).max(4);
        let layout = core::alloc::Layout::array::<T>(cap).map_err(|_| ENOMEM)?;
        // All types stored here have at most machine allocator alignment.
        let new = NonNull::new(unsafe { kmalloc(layout.size()) }.cast::<T>()).ok_or(ENOMEM)?;
        unsafe {
            ptr::copy_nonoverlapping(self.ptr.as_ptr(), new.as_ptr(), self.len);
            if self.cap != 0 {
                kfree(self.ptr.as_ptr().cast());
            }
        }
        self.ptr = new;
        self.cap = cap;
        Ok(())
    }
    pub fn insert(&mut self, pos: usize, item: T) -> Result<()> {
        assert!(pos <= self.len);
        self.reserve(self.len.checked_add(1).ok_or(ENOMEM)?)?;
        unsafe {
            let p = self.ptr.as_ptr().add(pos);
            ptr::copy(p, p.add(1), self.len - pos);
            p.write(item);
        }
        self.len += 1;
        Ok(())
    }
    pub fn push(&mut self, item: T) -> Result<()> {
        self.insert(self.len, item)
    }
    pub fn remove(&mut self, pos: usize) -> T {
        assert!(pos < self.len);
        unsafe {
            let p = self.ptr.as_ptr().add(pos);
            let value = p.read();
            self.len -= 1;
            ptr::copy(p.add(1), p, self.len - pos);
            value
        }
    }
}

impl<T: Copy> List<T> {
    pub fn truncate(&mut self, len: usize) {
        self.len = self.len.min(len);
    }
    pub fn from_slice(src: &[T]) -> Result<Self> {
        let mut list = Self::new();
        list.reserve(src.len())?;
        unsafe {
            ptr::copy_nonoverlapping(src.as_ptr(), list.ptr.as_ptr(), src.len());
        }
        list.len = src.len();
        Ok(list)
    }
}
impl List<u8> {
    pub fn zeros(len: usize) -> Result<Self> {
        let mut list = Self::new();
        list.reserve(len)?;
        unsafe {
            ptr::write_bytes(list.ptr.as_ptr(), 0, len);
        }
        list.len = len;
        Ok(list)
    }
}
impl<T> Deref for List<T> {
    type Target = [T];
    fn deref(&self) -> &[T] {
        unsafe { slice::from_raw_parts(self.ptr.as_ptr(), self.len) }
    }
}
impl<T> DerefMut for List<T> {
    fn deref_mut(&mut self) -> &mut [T] {
        unsafe { slice::from_raw_parts_mut(self.ptr.as_ptr(), self.len) }
    }
}
impl<T> Drop for List<T> {
    fn drop(&mut self) {
        unsafe {
            ptr::drop_in_place(&mut **self);
            if self.cap != 0 {
                kfree(self.ptr.as_ptr().cast());
            }
        }
    }
}

pub fn boxed<T>(value: T) -> Result<*mut T> {
    let p = NonNull::new(unsafe { kmalloc(mem::size_of::<T>()) }.cast::<T>()).ok_or(ENOMEM)?;
    unsafe {
        p.as_ptr().write(value);
    }
    Ok(p.as_ptr())
}
pub unsafe fn unbox<T>(p: *mut T) {
    ptr::drop_in_place(p);
    kfree(p.cast());
}
