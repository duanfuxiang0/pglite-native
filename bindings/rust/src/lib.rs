//! Synchronous, single-session libpglite binding. Values are UTF-8 or SQL NULL.
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::ptr::null_mut;

type Handle = *mut c_void;
type Text = *const c_char;

extern "C" {
    fn pglite_open(path: Text, db: *mut Handle) -> c_int;
    fn pglite_connect(db: Handle, conn: *mut Handle) -> c_int;
    fn pglite_query_params(
        conn: Handle,
        sql: Text,
        args: *const Text,
        count: usize,
        result: *mut Handle,
        error: *mut *mut c_char,
    ) -> c_int;
    fn pglite_result_row_count(r: Handle) -> i64;
    fn pglite_result_column_count(r: Handle) -> i32;
    fn pglite_result_column_name(r: Handle, col: i32) -> Text;
    fn pglite_value_text(r: Handle, col: i32, row: i64) -> Text;
    fn pglite_error_sqlstate(conn: Handle) -> Text;
    fn pglite_free_error(error: *mut c_char);
    fn pglite_destroy_result(r: *mut Handle);
    fn pglite_disconnect(conn: *mut Handle);
    fn pglite_shutdown(db: *mut Handle) -> c_int;
}

#[derive(Debug)]
pub struct Error {
    pub message: String,
    pub sqlstate: Option<String>,
}

impl Error {
    fn new(message: &str) -> Self {
        Self {
            message: message.to_owned(),
            sqlstate: None,
        }
    }
}

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for Error {}

#[derive(Debug)]
pub struct Rows {
    pub columns: Vec<String>,
    pub rows: Vec<Vec<Option<String>>>,
}

pub struct Database {
    db: Handle,
    conn: Handle,
}

struct NativeResult(Handle);

impl Drop for NativeResult {
    fn drop(&mut self) {
        unsafe { pglite_destroy_result(&mut self.0) }
    }
}

fn encode(s: &str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::new("embedded NUL"))
}

// Copy immediately while the owning result or connection is alive.
unsafe fn copy(ptr: Text) -> Option<String> {
    if ptr.is_null() {
        None
    } else {
        Some(CStr::from_ptr(ptr).to_string_lossy().into_owned())
    }
}

impl Database {
    pub fn open(path: &str) -> Result<Self, Error> {
        let path = encode(path)?;
        let mut db = Self {
            db: null_mut(),
            conn: null_mut(),
        };
        unsafe {
            if pglite_open(path.as_ptr(), &mut db.db) != 0 {
                return Err(Error::new("pglite_open failed"));
            }
            if pglite_connect(db.db, &mut db.conn) != 0 {
                return Err(Error::new("pglite_connect failed"));
            }
        }
        Ok(db)
    }

    pub fn query(&mut self, sql: &str, params: &[Option<&str>]) -> Result<Rows, Error> {
        let sql = encode(sql)?;
        let owned: Vec<_> = params
            .iter()
            .map(|p| p.map(encode).transpose())
            .collect::<Result<_, _>>()?;
        let args: Vec<Text> = owned
            .iter()
            .map(|v| v.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()))
            .collect();
        let mut r = NativeResult(null_mut());
        let mut message = null_mut();
        // All C strings and the pointer array outlive this synchronous call.
        unsafe {
            if pglite_query_params(
                self.conn,
                sql.as_ptr(),
                args.as_ptr(),
                args.len(),
                &mut r.0,
                &mut message,
            ) != 0
            {
                let err = Error {
                    message: copy(message).unwrap_or_else(|| "query failed".to_owned()),
                    sqlstate: copy(pglite_error_sqlstate(self.conn)),
                };
                pglite_free_error(message);
                return Err(err);
            }
            let nc = pglite_result_column_count(r.0);
            let columns = (0..nc)
                .map(|c| copy(pglite_result_column_name(r.0, c)).unwrap_or_default())
                .collect();
            let rows = (0..pglite_result_row_count(r.0))
                .map(|i| {
                    (0..nc)
                        .map(|c| copy(pglite_value_text(r.0, c, i)))
                        .collect()
                })
                .collect();
            Ok(Rows { columns, rows })
        }
    }
}

impl Drop for Database {
    fn drop(&mut self) {
        unsafe {
            pglite_disconnect(&mut self.conn);
            if !self.db.is_null() {
                pglite_shutdown(&mut self.db);
            }
        }
    }
}
