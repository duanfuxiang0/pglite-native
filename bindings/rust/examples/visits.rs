use pglite_native::{Database, Error};

fn main() -> Result<(), Error> {
    let path = std::env::args()
        .nth(1)
        .expect("provide a database directory");
    let mut db = Database::open(&path)?;
    db.query(
        "CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)",
        &[],
    )?;
    let result = db.query(
        "INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note",
        &[Some("O'Reilly 🐘"), None],
    )?;
    let row = &result.rows[0];
    assert_eq!(row[2], None);
    println!(
        "{}\t{}\tNULL",
        row[0].as_ref().unwrap(),
        row[1].as_ref().unwrap()
    );
    assert_eq!(
        db.query("SELECT 1/0", &[]).unwrap_err().sqlstate.as_deref(),
        Some("22012")
    );
    Ok(())
}
