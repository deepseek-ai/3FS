#include <jinja2cpp/template.h>

#include "common/utils/ConfigBase.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {
TEST(Jinja2Test, testHelloWorld) {
  std::string source = R"(
{{ ("Hello", 'world') | join }}!!!
{{ ("Hello", 'world') | join(', ') }}!!!
{{ ("Hello", 'world') | join(d = '; ') }}!!!
{{ ("Hello", 'world') | join(d = '; ') | lower }}!!!)";

  jinja2::Template tpl;
  tpl.Load(source);

  std::string result = tpl.RenderAsString(jinja2::ValuesMap()).value();
  auto expected = R"(
Helloworld!!!
Hello, world!!!
Hello; world!!!
hello; world!!!)";
  ASSERT_EQ(result, expected);
}

TEST(Jinja2Test, testBasic) {
  std::string enum2StringConvertor = R"(
inline const char* {{enumName}}ToString({{enumName}} e)
{
    switch (e)
    {
{% for item in items %}
    case {{item}}:
        return "{{item}}";
{% endfor %}
    }
    return "Unknown Item";
})";

  jinja2::ValuesMap params;
  params["enumName"] = "Animals";
  params["items"] = jinja2::ValuesList({"Dog", "Cat", "Monkey", "Elephant"});

  jinja2::Template tpl;
  tpl.Load(enum2StringConvertor);

  std::string result = tpl.RenderAsString(params).value();
  auto expected = R"(
inline const char* AnimalsToString(Animals e)
{
    switch (e)
    {

    case Dog:
        return "Dog";

    case Cat:
        return "Cat";

    case Monkey:
        return "Monkey";

    case Elephant:
        return "Elephant";

    }
    return "Unknown Item";
})";
  ASSERT_EQ(result, expected);
}

TEST(Jinja2Test, testRenderConfig) {
  struct Config : public ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(queue_size, 0);
  };

  std::string rawConfig = R"(
    {% set specialNodes = [1, 3, 5] %}
    {% if env['nodeId'] in specialNodes %}
    queue_size = 10
    {% else %}
    queue_size = 20
    {% endif %}
  )";

  jinja2::ValuesMap params1, params2;
  params1["env"] = jinja2::ValuesMap({{"nodeId", 1}});
  params2["env"] = jinja2::ValuesMap({{"nodeId", 2}});

  jinja2::Template tpl;
  tpl.Load(rawConfig);

  Config conf;

  toml::table result = toml::parse(tpl.RenderAsString(params1).value());
  ASSERT_TRUE(conf.update(result));
  ASSERT_EQ(conf.queue_size(), 10);

  result = toml::parse(tpl.RenderAsString(params2).value());
  ASSERT_TRUE(conf.update(result));
  ASSERT_EQ(conf.queue_size(), 20);
}
}  // namespace
}  // namespace hf3fs::test
