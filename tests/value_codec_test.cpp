#include <iostream>
#include <stdexcept>
#include <gyldan/engine/value_codec.h>

int main() {
    using namespace gyldan;
    try {
        const std::vector<core::Value> values{
            core::Value::string(std::string("a\0\xff", 3)),
            core::Value::string(""),
            core::Value::bytes({0x61, 0, 0xff}),
            core::Value::bytes({}),
            core::Value::integer(
                core::NumericCodec::integer(std::numeric_limits<std::int64_t>::min())),
            core::Value::real(-0.0),
            core::Value::real(std::bit_cast<double>(std::uint64_t{0xfff8000000000123})),
            core::Value::bigint(bigint::BigInt::parse("-123456789012345678901234567890")),
            core::Value::bigint(bigint::BigInt::from_int64(0)),
            core::Value::boolean(false),
            core::Value::null(),
            core::Value::null_reference(),
            core::Value::reference(base::Uuid{})};
        for (const auto &value : values) {
            if (engine::ValueCodec<>::decode(engine::ValueCodec<>::encode(value)) != value) {
                throw std::runtime_error("value content or type changed");
            }
        }
        if (engine::ValueCodec<>::encode(core::Value::bytes({0x61, 0, 0xff})) !=
                base::Bytes{8, 0x61, 0, 0xff} ||
            engine::ValueCodec<>::encode(core::Value::string(std::string("a\0\xff", 3))) !=
                base::Bytes{1, 0x61, 0, 0xff}) {
            throw std::runtime_error("bytes and text did not retain distinct storage tags");
        }
        const std::vector<core::Key> keys{
            core::Key::none(),
            core::Key::flag(false),
            core::Key::flag(true),
            core::Key::integer(bigint::BigInt::parse("-123456789012345678901234567890")),
            core::Key::index(core::NumericCodec::position(5)),
            core::Key::real(5.0),
            core::Key::text(std::string("a\0b", 3))};
        for (const auto &key : keys) {
            key_encoding::KeyWriter writer;
            engine::KeyCodec<>::append(writer, key);
            key_encoding::KeyReader reader(writer.bytes());
            if (engine::KeyCodec<>::decode(reader.next()) != key || !reader.at_end()) {
                throw std::runtime_error("key changed across semantic bridge");
            }
        }
        bool rejected = false;
        try {
            static_cast<void>(engine::ValueCodec<>::decode(base::Bytes{255}));
        } catch (const base::Damaged &) {
            rejected = true;
        }
        if (!rejected) {
            throw std::runtime_error("damaged value tag accepted");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
