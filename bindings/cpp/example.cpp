#include "pglite.hpp"
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        pglite::Database db(argv[1]);
        db.query("CREATE TABLE IF NOT EXISTS visits (id serial, name text, note text)");
        auto result = db.query("INSERT INTO visits(name,note) VALUES ($1,$2) RETURNING id,name,note",
                               {"O'Reilly 🐘", std::nullopt});
        auto& row = result.rows.at(0);
        std::cout << row.at(0).value() << '\t' << row.at(1).value() << '\t'
                  << row.at(2).value_or("NULL") << '\n';
        try {
            db.query("SELECT 1/0");
            return 1;
        } catch (const pglite::Error& e) {
            if (e.sqlstate != "22012") throw;
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
