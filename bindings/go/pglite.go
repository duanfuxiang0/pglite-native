// Package pglite runs one native PostgreSQL backend inside the host process.
package pglite

/*
#cgo pkg-config: pglite
#include <stdlib.h>
#include <pglite.h>
*/
import "C"
import (
	"errors"
	"strings"
	"sync"
	"unicode/utf8"
	"unsafe"
)

type DB struct {
	mu   sync.Mutex
	db   C.pglite_database
	conn C.pglite_connection
}

type Error struct {
	Message  string
	SQLState string
}

func (e *Error) Error() string { return e.Message }

type Result struct {
	Columns []string
	Rows    [][]*string
}

// Text boxes an input value. Pass nil for SQL NULL.
func Text(v string) *string { return &v }

func toCString(value string) (*C.char, error) {
	if !utf8.ValidString(value) || strings.ContainsRune(value, 0) {
		return nil, errors.New("expected UTF-8 text without NUL")
	}
	return C.CString(value), nil
}

func Open(path string) (*DB, error) {
	arg, err := toCString(path)
	if err != nil {
		return nil, err
	}
	defer C.free(unsafe.Pointer(arg))
	db := new(DB)
	if C.pglite_open(arg, &db.db) != C.PGLITE_SUCCESS {
		return nil, errors.New("pglite_open failed")
	}
	if C.pglite_connect(db.db, &db.conn) != C.PGLITE_SUCCESS {
		db.Close()
		return nil, errors.New("pglite_connect failed")
	}
	return db, nil
}

// Query executes one statement with positional text parameters ($1, $2, ...).
func (d *DB) Query(sql string, params ...*string) (Result, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.conn == nil {
		return Result{}, errors.New("database is closed")
	}
	q, err := toCString(sql)
	if err != nil {
		return Result{}, err
	}
	defer C.free(unsafe.Pointer(q))
	if len(params) > 65535 {
		return Result{}, errors.New("too many parameters")
	}
	args := make([]*C.char, len(params))
	defer func() {
		for _, arg := range args {
			C.free(unsafe.Pointer(arg))
		}
	}()
	for i, p := range params {
		if p != nil {
			args[i], err = toCString(*p)
			if err != nil {
				return Result{}, err
			}
		}
	}
	var r C.pglite_result
	var msg *C.char
	if C.pglite_query_params(d.conn, q, unsafe.SliceData(args), C.size_t(len(args)), &r, &msg) != C.PGLITE_SUCCESS {
		defer C.pglite_free_error(msg)
		reason := "query failed"
		if msg != nil {
			reason = C.GoString(msg)
		}
		return Result{}, &Error{reason, C.GoString(C.pglite_error_sqlstate(d.conn))}
	}
	defer C.pglite_destroy_result(&r)
	result := Result{
		Columns: make([]string, int(C.pglite_result_column_count(r))),
		Rows:    make([][]*string, int(C.pglite_result_row_count(r))),
	}
	for i := range result.Columns {
		result.Columns[i] = C.GoString(C.pglite_result_column_name(r, C.int32_t(i)))
	}
	for y := range result.Rows {
		row := make([]*string, len(result.Columns))
		for x := range row {
			v := C.pglite_value_text(r, C.int32_t(x), C.int64_t(y))
			if v != nil {
				row[x] = Text(C.GoString(v))
			}
		}
		result.Rows[y] = row
	}
	return result, nil
}

// Close performs terminal shutdown. Opening another DB requires a new process.
func (d *DB) Close() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	C.pglite_disconnect(&d.conn)
	if d.db != nil && C.pglite_shutdown(&d.db) != C.PGLITE_SUCCESS {
		return errors.New("shutdown failed")
	}
	return nil
}
