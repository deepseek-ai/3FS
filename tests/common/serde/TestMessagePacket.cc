#include "common/serde/MessagePacket.h"
#include "common/serde/Serde.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::serde::test {
namespace {

struct Demo {
  bool operator==(const Demo &) const = default;

  SERDE_STRUCT_FIELD(foo, int{}, nullptr);
  SERDE_STRUCT_FIELD(bar, std::string{}, nullptr);
};

TEST(TestMessagePacket, Normal) {
  // send.
  Demo req;
  req.foo = 100;
  req.bar = "Good";
  MessagePacket send(req);
  auto bytes = serde::serialize(send);
  XLOGF(INFO, "send json: {}, binary: {:02X}", send, fmt::join(bytes, "-"));

  // recv.
  MessagePacket recv;
  ASSERT_OK(serde::deserialize(recv, bytes));
  Demo rsp;
  ASSERT_OK(serde::deserialize(rsp, recv.payload));
  ASSERT_EQ(req, rsp);
  XLOGF(INFO, "rsp json: {}", rsp);
}

TEST(TestMessagePacket, RawPayload) {
  Demo payload;
  payload.foo = 4242;
  payload.bar = "RawPayloadContent";

  // A packet built normally, with the typed payload object.
  MessagePacket normal(payload);
  normal.uuid = 7;
  normal.serviceId = 11;
  normal.methodId = 5;
  auto normalBytes = serde::serialize(normal);

  // The same packet built from the pre-serialized payload content via RawPayload. The bytes held are
  // exactly serde::serialize(payload) (what PointerWrapper emits between tableBegin/tableEnd).
  auto payloadContent = serde::serialize(payload);
  MessagePacket<RawPayload> raw{RawPayload{payloadContent}};
  raw.uuid = 7;
  raw.serviceId = 11;
  raw.methodId = 5;
  auto rawBytes = serde::serialize(raw);

  // The two on-wire representations must be byte-identical, proving RawPayload splicing is wire
  // compatible with normal serialization.
  ASSERT_EQ(normalBytes, rawBytes);

  // And the spliced packet deserializes back to the original payload.
  MessagePacket recv;
  ASSERT_OK(serde::deserialize(recv, rawBytes));
  ASSERT_EQ(recv.uuid, 7u);
  ASSERT_EQ(recv.serviceId, 11u);
  ASSERT_EQ(recv.methodId, 5u);
  Demo got;
  ASSERT_OK(serde::deserialize(got, recv.payload));
  ASSERT_EQ(got, payload);
}

}  // namespace
}  // namespace hf3fs::serde::test
