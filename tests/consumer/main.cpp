#include <iostream>
#include <string>
#include "world.h"

int main() {
    try {
        engine_consumer::Database database(engine_consumer::database_id(), {});
        auto session = database.open(gyldan::base::CountingUuidSource{});
        auto root = session->get_handle("main");
        if (root.version().layers().front().change != gyldan::core::ChangeNumber::first()) {
            return 1;
        }
        const auto before = root.fixed();
        const auto payload = gyldan::core::Value::string(std::string("a\0b", 3));
        root.start_transaction();
        root.set_store("consumer", gyldan::core::Key::none(), payload);
        const auto change = root.commit();
        if (change != gyldan::core::ChangeNumber::first().next()) {
            return 2;
        }
        if (before.try_get_store("consumer") ||
            root.at(change).try_get_store("consumer") != payload) {
            return 3;
        }
        if (!engine_consumer::codec_round_trip(payload)) {
            return 4;
        }
        const auto identity = root.uuid();
        session.reset();
        auto reopened = database.open(gyldan::base::CountingUuidSource{});
        auto again = reopened->get_handle("main");
        if (again.uuid() != identity || again.try_get_store("consumer") != payload) {
            return 5;
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 6;
    }
}
