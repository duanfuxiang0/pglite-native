package main

import (
	"fmt"
	"os"

	pglite "github.com/duanfuxiang0/pglite-native/bindings/go"
)

func main() {
	db, err := pglite.Open(os.Args[1])
	if err != nil {
		panic(err)
	}
	defer db.Close()
	if _, err = db.Query("CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)"); err != nil {
		panic(err)
	}
	res, err := db.Query("INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note", pglite.Text("O'Reilly 🐘"), nil)
	if err != nil {
		panic(err)
	}
	row := res.Rows[0]
	if row[2] != nil {
		panic("expected SQL NULL")
	}
	fmt.Printf("%s\t%s\tNULL\n", *row[0], *row[1])
	_, err = db.Query("SELECT 1/0")
	if e, ok := err.(*pglite.Error); !ok || e.SQLState != "22012" {
		panic("expected SQLSTATE 22012")
	}
}
