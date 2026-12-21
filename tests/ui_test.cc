// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include "debugger/debugger.h"
#include "input/input_manager.h"
#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "test_cook_helper.h"
#include "ui/binding.h"
#include "ui/controls.h"
#include "ui/data_source.h"
#include "ui/font.h"
#include "ui/mesh_generator.h"
#include "ui/panel.h"
#include "ui/style_resolver.h"
#include "ui/ui_document.h"
#include "ui/ui_system.h"
#include "ui/uxml.h"

using namespace Mercury;
using namespace Mercury::UI;

namespace {

std::shared_ptr<StyleSheet> CookStyleSheet(
    std::string_view uss, std::string_view rel_path = "ui/inline.uss") {
  const auto dir = Mercury::test::MakeCookTempDir("mercury_ui_uss");
  std::string error;
  const auto path =
      Mercury::test::WriteAndCookAsset(dir, rel_path, uss, &error);
  EXPECT_FALSE(path.empty()) << error;
  std::shared_ptr<StyleSheet> sheet;
  if (!path.empty()) {
    UIResources res;
    sheet = res.LoadStyleSheet(path.string());
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return sheet;
}

std::shared_ptr<VisualTreeAsset> CookUxml(
    std::string_view uxml, std::string_view rel_path = "ui/inline.uxml") {
  const auto dir = Mercury::test::MakeCookTempDir("mercury_ui_uxml");
  std::string error;
  const auto path =
      Mercury::test::WriteAndCookAsset(dir, rel_path, uxml, &error);
  EXPECT_FALSE(path.empty()) << error;
  std::shared_ptr<VisualTreeAsset> asset;
  if (!path.empty()) {
    UIResources res;
    asset = res.LoadUxml(path.string());
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return asset;
}

// A panel with no theme, so tests only see their own rules.
struct TestPanel {
  UIResources resources;
  Panel panel{&resources};
  TestPanel() {
    resources.Override("test://empty.uss", std::make_shared<StyleSheet>());
    PanelSettings settings;
    settings.theme_style_sheet = "test://empty.uss";
    panel.SetSettings(settings);
  }
  glm::vec2 size{800, 600};
  void Update() { panel.Update(1.0 / 60.0, size); }
  void Update(glm::vec2 new_size) {
    size = new_size;
    Update();
  }
  VisualElement* root() { return panel.visualTree(); }
};

UIInputFrame PointerAt(glm::vec2 p) {
  UIInputFrame frame;
  frame.pointer = p;
  return frame;
}

void Click(TestPanel& t, glm::vec2 p) {
  UIInputFrame move = PointerAt(p);
  t.panel.DispatchInput(move);
  UIInputFrame frame = PointerAt(p);
  frame.events.push_back({UIInputEvent::Type::kPointerDown, 0});
  frame.events.push_back({UIInputEvent::Type::kPointerUp, 0});
  t.panel.DispatchInput(frame);
  t.Update();
}

}  // namespace

// ------------------------------------------------------------------ USS ---

TEST(Uss, LoadsCookedRulesSelectorsAndValues) {
  auto sheet = CookStyleSheet(R"(
/* comment */
@import url("base.uss");
:root { --accent: #ff0000; }
.hud, #score > Label:hover {
    width: 50%;
    margin: 4px 8px;
    color: var(--accent);
}
)",
                              "ui/hud.uss");
  ASSERT_TRUE(sheet);
  ASSERT_EQ(sheet->imports.size(), 1u);
  EXPECT_EQ(sheet->imports[0], "res://ui/base.uss");
  ASSERT_EQ(sheet->rules.size(), 2u);
  const StyleRule& rule = sheet->rules[1];
  ASSERT_EQ(rule.selectors.size(), 2u);
  EXPECT_EQ(rule.selectors[0].text, ".hud");
  const ComplexSelector& complex = rule.selectors[1];
  ASSERT_EQ(complex.parts.size(), 2u);
  EXPECT_EQ(complex.parts[0].name, "score");
  EXPECT_EQ(complex.parts[1].type, "Label");
  EXPECT_EQ(complex.parts[1].pseudo, kPseudoHover);
  EXPECT_EQ(complex.combinators[0], ComplexSelector::Combinator::kChild);
  // #id beats classes beats types.
  EXPECT_GT(complex.specificity, rule.selectors[0].specificity);
  // Pre-parsed declarations (width + 4 margin sides) live in
  // rule.typed_declarations; dynamic var(--accent) stays in rule.declarations
  // for cascade resolution.
  EXPECT_GE(rule.typed_declarations.size() + rule.declarations.size(), 5u);
}

TEST(Uss, RollABallScoreCooksAndLoads) {
  const auto root =
      std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/roll_a_ball";
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(root, &error)) << error;
  UIResources res;
  auto sheet =
      res.LoadStyleSheet((root / "Content/Interface/score.uss").string());
  ASSERT_TRUE(sheet);
  EXPECT_GT(sheet->rules.size(), 0u);
}

// --------------------------------------------------------------- Cascade --

TEST(Cascade, SpecificityOrderInheritanceAndInline) {
  TestPanel t;
  t.root()->AddStyleSheet(CookStyleSheet(R"(
:root { --size: 20px; }
Label { color: blue; font-size: var(--size); }
.big { font-size: 30px; }
#title { color: red; }
.parent { color: green; }
.box Label { width: 40px; }
)"));
  auto* parent = t.root()->Emplace<VisualElement>();
  parent->AddToClassList("parent");
  auto* child = parent->Emplace<VisualElement>();
  auto* label = parent->Emplace<Label>("hi");
  label->SetName("title");
  label->AddToClassList("big");
  t.Update();

  EXPECT_NEAR(child->resolvedStyle().color.rgba.g, 128 / 255.0f,
              1e-5);                                           // inherited
  EXPECT_EQ(label->resolvedStyle().color, Color(1, 0, 0, 1));  // #id wins
  EXPECT_EQ(label->resolvedStyle().fontSize, 30.0f);   // class beats type
  EXPECT_TRUE(label->resolvedStyle().width.IsAuto());  // .box doesn't match

  parent->AddToClassList("box");
  label->style().color = Color(1, 1, 0, 1);
  t.Update();
  EXPECT_EQ(label->resolvedStyle().width, Length::Px(40));
  EXPECT_EQ(label->resolvedStyle().color, Color(1, 1, 0, 1));  // inline wins

  label->RemoveFromClassList("big");
  t.Update();
  EXPECT_EQ(label->resolvedStyle().fontSize, 20.0f);  // from the variable
}

TEST(Cascade, PseudoStates) {
  TestPanel t;
  t.root()->AddStyleSheet(
      CookStyleSheet(".b { width: 10px; } .b:hover { width: 20px; } "
                     ".b:disabled { width: 5px; }"));
  auto* b = t.root()->Emplace<VisualElement>();
  b->AddToClassList("b");
  t.Update();
  EXPECT_EQ(b->resolvedStyle().width, Length::Px(10));
  b->SetPseudoState(kPseudoHover, true);
  t.Update();
  EXPECT_EQ(b->resolvedStyle().width, Length::Px(20));
  b->SetEnabled(false);
  t.Update();
  EXPECT_EQ(b->resolvedStyle().width, Length::Px(5));
}

TEST(Cascade, Transitions) {
  TestPanel t;
  t.root()->AddStyleSheet(
      CookStyleSheet(".b { width: 0px; transition: width 1s linear; } "
                     ".b.wide { width: 100px; }"));
  auto* b = t.root()->Emplace<VisualElement>();
  b->AddToClassList("b");
  t.Update();
  b->AddToClassList("wide");
  t.Update();  // transition starts at this time
  t.panel.Update(0.5, {800, 600});
  EXPECT_NEAR(b->resolvedStyle().width.value, 50.0f, 2.0f);
  t.panel.Update(0.6, {800, 600});
  EXPECT_EQ(b->resolvedStyle().width, Length::Px(100));
  EXPECT_FALSE(b->HasRunningTransitions());
}

// ---------------------------------------------------------------- Layout --

TEST(Layout, FlexRowGrowPercentAndAbsolute) {
  TestPanel t;
  auto* row = t.root()->Emplace<VisualElement>();
  row->style().flexDirection = FlexDirection::kRow;
  row->style().height = Length::Px(100);
  row->style().SetPadding(Length::Px(10));
  auto* a = row->Emplace<VisualElement>();
  a->style().width = Length::Px(100);
  auto* b = row->Emplace<VisualElement>();
  b->style().flexGrow = 1.0f;
  auto* c = row->Emplace<VisualElement>();
  c->style().width = Length::Percent(25);
  auto* abs = t.root()->Emplace<VisualElement>();
  abs->style().position = Position::kAbsolute;
  abs->style().right = Length::Px(0);
  abs->style().bottom = Length::Px(0);
  abs->style().width = Length::Px(50);
  abs->style().height = Length::Px(20);
  t.Update({800, 600});

  EXPECT_EQ(row->layout(), (Rect{0, 0, 800, 100}));
  EXPECT_EQ(a->layout(), (Rect{10, 10, 100, 80}));  // stretched by align-items
  // 780 inner width: 100 + 25% (195) leaves 485 for b.
  EXPECT_EQ(c->layout().width, 195.0f);
  EXPECT_EQ(b->layout().width, 485.0f);
  EXPECT_EQ(abs->layout(), (Rect{750, 580, 50, 20}));
  EXPECT_EQ(b->worldBound(), (Rect{110, 10, 485, 80}));
}

TEST(Layout, TextIsMeasured) {
  TestPanel t;
  auto* label = t.root()->Emplace<Label>("Hello world");
  label->style().alignSelf = Align::kFlexStart;
  t.Update();
  EXPECT_GT(label->layout().width, 40.0f);
  EXPECT_GT(label->layout().height, 10.0f);
  const float one_line = label->layout().height;

  label->style().width = Length::Px(30);
  t.Update();
  EXPECT_GT(label->layout().height, one_line * 1.5f);  // wrapped
}

TEST(Layout, PanelScaleWithScreenSize) {
  PanelSettings settings;
  settings.scale_mode = PanelScaleMode::kScaleWithScreenSize;
  settings.reference_resolution = {800, 600};
  EXPECT_FLOAT_EQ(ComputePanelScale(settings, {1600, 1200}, 1.0f), 2.0f);
  settings.match = 1.0f;
  EXPECT_FLOAT_EQ(ComputePanelScale(settings, {1600, 600}, 1.0f), 1.0f);
}

// ------------------------------------------------------------------ UXML --

TEST(Uxml, CookedCloneAndQuery) {
  TestPanel t;
  const char* xml = R"(<ui:UXML xmlns:ui="Mercury.UI">
  <ui:VisualElement name="bar" class="top hud" style="height: 40px; flex-direction: row;">
    <ui:Label name="score" text="0" />
    <ui:Button name="pause" text="Pause" />
    <ui:Slider name="volume" low-value="0" high-value="1" value="0.5" />
    <ui:Label name="bound" text="-">
      <Bindings>
        <ui:DataBinding property="text" data-source-path="score" />
      </Bindings>
    </ui:Label>
  </ui:VisualElement>
  <ui:ScrollView name="list"><ui:Label text="in scroll" /></ui:ScrollView>
</ui:UXML>)";
  auto asset = CookUxml(xml, "ui/hud.uxml");
  ASSERT_TRUE(asset);
  asset->CloneTree(t.root(), t.resources);
  t.Update();

  auto* bar = t.root()->Q("bar");
  ASSERT_TRUE(bar);
  EXPECT_TRUE(bar->ClassListContains("hud"));
  EXPECT_EQ(bar->resolvedStyle().flexDirection, FlexDirection::kRow);
  EXPECT_EQ(bar->layout().height, 40.0f);
  ASSERT_TRUE(t.root()->Q<Label>("score"));
  EXPECT_EQ(t.root()->Q<Button>("pause")->text(), "Pause");
  EXPECT_FLOAT_EQ(t.root()->Q<Slider>("volume")->value(), 0.5f);
  EXPECT_EQ(t.root()->Query<Label>().ToList().size(), 3u);
  EXPECT_TRUE(t.root()->Q<Label>("bound")->GetBinding("text"));
  // Children of a ScrollView go into its content container.
  auto* scroll = t.root()->Q<ScrollView>("list");
  EXPECT_EQ(scroll->childCount(), 1);
  EXPECT_EQ(scroll->contentContainer()->childCount(), 1);
}

TEST(Uxml, TemplatesAndOverrides) {
  TestPanel t;
  t.resources.Override("res://ui/row.uxml",
                       CookUxml(R"(<ui:UXML xmlns:ui="Mercury.UI">
    <ui:Label name="title" text="default" />
  </ui:UXML>)",
                                "ui/row.uxml"));
  auto asset = CookUxml(R"(<ui:UXML xmlns:ui="Mercury.UI">
    <ui:Template name="Row" src="row.uxml" />
    <ui:Instance template="Row" name="first">
      <ui:AttributeOverrides element-name="title" text="Row 1" />
    </ui:Instance>
    <ui:Instance template="Row" name="second" />
  </ui:UXML>)",
                        "ui/list.uxml");
  ASSERT_TRUE(asset);
  asset->CloneTree(t.root(), t.resources);
  EXPECT_EQ(t.root()->Q("first")->Q<Label>("title")->text(), "Row 1");
  EXPECT_EQ(t.root()->Q("second")->Q<Label>("title")->text(), "default");
  EXPECT_TRUE(dynamic_cast<TemplateContainer*>(t.root()->Q("first")));
}

// ---------------------------------------------------------------- Events --

TEST(Events, TrickleDownTargetBubbleUpAndStop) {
  TestPanel t;
  auto* outer = t.root()->Emplace<VisualElement>();
  outer->style().width = Length::Px(100);
  outer->style().height = Length::Px(100);
  auto* inner = outer->Emplace<VisualElement>();
  inner->style().width = Length::Px(50);
  inner->style().height = Length::Px(50);
  t.Update();

  std::vector<std::string> order;
  outer->RegisterCallback<PointerDownEvent>(
      [&](PointerDownEvent&) { order.push_back("outer-trickle"); },
      TrickleDown::kTrickleDown);
  outer->RegisterCallback<PointerDownEvent>(
      [&](PointerDownEvent&) { order.push_back("outer"); });
  inner->RegisterCallback<PointerDownEvent>(
      [&](PointerDownEvent&) { order.push_back("inner"); });

  UIInputFrame frame = PointerAt({10, 10});
  frame.events.push_back({UIInputEvent::Type::kPointerDown, 0});
  t.panel.DispatchInput(frame);
  EXPECT_EQ(order,
            (std::vector<std::string>{"outer-trickle", "inner", "outer"}));

  order.clear();
  inner->RegisterCallback<PointerDownEvent>(
      [](PointerDownEvent& e) { e.StopPropagation(); });
  t.panel.DispatchInput(frame);
  EXPECT_EQ(order, (std::vector<std::string>{"outer-trickle", "inner"}));

  // Picking ignores elements with picking-mode Ignore.
  inner->SetPickingMode(PickingMode::kIgnore);
  EXPECT_EQ(t.panel.Pick({10, 10}), outer);
  EXPECT_EQ(t.panel.Pick({200, 200}), nullptr);
}

TEST(Events, ButtonClickHoverAndDisabled) {
  TestPanel t;
  auto* button = t.root()->Emplace<Button>("Go");
  button->style().width = Length::Px(80);
  button->style().height = Length::Px(30);
  t.Update();
  int clicks = 0;
  button->clicked += [&] { clicks++; };

  Click(t, {10, 10});
  EXPECT_EQ(clicks, 1);
  EXPECT_TRUE(button->pseudoStates() & kPseudoHover);
  EXPECT_TRUE(t.panel.IsPointerOverUI());
  EXPECT_EQ(t.panel.focusedElement(), button);

  // Released outside: no click.
  UIInputFrame down = PointerAt({10, 10});
  down.events.push_back({UIInputEvent::Type::kPointerDown, 0});
  t.panel.DispatchInput(down);
  UIInputFrame up = PointerAt({300, 300});
  up.events.push_back({UIInputEvent::Type::kPointerUp, 0});
  t.panel.DispatchInput(up);
  EXPECT_EQ(clicks, 1);
  EXPECT_FALSE(button->pseudoStates() & kPseudoHover);

  button->SetEnabled(false);
  Click(t, {10, 10});
  EXPECT_EQ(clicks, 1);

  // Enter submits the focused button.
  button->SetEnabled(true);
  button->Focus();
  UIInputFrame enter;
  enter.events.push_back({UIInputEvent::Type::kKeyDown, 0, KeyCode::kEnter});
  t.panel.DispatchInput(enter);
  EXPECT_EQ(clicks, 2);
}

TEST(Events, ToggleSliderAndTabFocus) {
  TestPanel t;
  auto* toggle = t.root()->Emplace<Toggle>();
  toggle->style().height = Length::Px(20);
  auto* slider = t.root()->Emplace<Slider>(0.0f, 100.0f);
  slider->style().height = Length::Px(20);
  slider->visualInput()->style().flexGrow = 1.0f;
  slider->style().flexDirection = FlexDirection::kRow;
  t.Update({200, 100});

  bool changed = false;
  toggle->RegisterValueChangedCallback<bool>(
      [&](ChangeEvent<bool>& e) { changed = e.newValue && !e.previousValue; });
  Click(t, {5, 5});
  EXPECT_TRUE(toggle->value());
  EXPECT_TRUE(changed);
  EXPECT_TRUE(toggle->pseudoStates() & kPseudoChecked);

  Click(t, {150, 30});  // 3/4 along the slider
  EXPECT_NEAR(slider->value(), 75.0f, 2.0f);

  t.panel.focusController().SwitchFocus(nullptr);
  UIInputFrame tab;
  tab.events.push_back({UIInputEvent::Type::kKeyDown, 0, KeyCode::kTab});
  t.panel.DispatchInput(tab);
  EXPECT_EQ(t.panel.focusedElement(), toggle);
  t.panel.DispatchInput(tab);
  EXPECT_EQ(t.panel.focusedElement(), slider);
}

TEST(Events, TextFieldEditing) {
  TestPanel t;
  t.panel.clipboard.set("pasted");
  auto* field = t.root()->Emplace<TextField>();
  t.Update();
  field->Focus();
  std::string last;
  field->RegisterValueChangedCallback<std::string>(
      [&](ChangeEvent<std::string>& e) { last = e.newValue; });

  UIInputFrame typing;
  for (char32_t c : std::u32string(U"héllo")) {
    typing.events.push_back({UIInputEvent::Type::kChar, 0, KeyCode::kNone, c});
  }
  typing.events.push_back(
      {UIInputEvent::Type::kKeyDown, 0, KeyCode::kBackspace});
  typing.events.push_back({UIInputEvent::Type::kKeyDown, 0, KeyCode::kHome});
  typing.events.push_back(
      {UIInputEvent::Type::kKeyDown, 0, KeyCode::kV, 0, {}, kModControl});
  t.panel.DispatchInput(typing);
  EXPECT_EQ(field->value(), "pastedhéll");
  EXPECT_EQ(last, "pastedhéll");

  UIInputFrame select_all;
  select_all.events.push_back(
      {UIInputEvent::Type::kKeyDown, 0, KeyCode::kA, 0, {}, kModControl});
  select_all.events.push_back(
      {UIInputEvent::Type::kChar, 0, KeyCode::kNone, U'x'});
  t.panel.DispatchInput(select_all);
  EXPECT_EQ(field->value(), "x");

  field->SetMaxLength(3);
  UIInputFrame more;
  for (char32_t c : std::u32string(U"abcdef")) {
    more.events.push_back({UIInputEvent::Type::kChar, 0, KeyCode::kNone, c});
  }
  t.panel.DispatchInput(more);
  EXPECT_EQ(field->value(), "xab");
}

TEST(Events, TextFieldSetValueWithoutNotifyIsPublicAndSilent) {
  TestPanel t;
  auto* field = t.root()->Emplace<TextField>();
  t.Update();

  int change_count = 0;
  std::string last_prev;
  std::string last_new;
  field->RegisterValueChangedCallback<std::string>(
      [&](ChangeEvent<std::string>& e) {
        ++change_count;
        last_prev = e.previousValue;
        last_new = e.newValue;
      });

  field->SetValueWithoutNotify("initial");
  EXPECT_EQ(field->value(), "initial");
  EXPECT_EQ(field->text(), "initial");
  EXPECT_EQ(field->DisplayText(), "initial");
  EXPECT_EQ(change_count, 0);

  field->SetMaxLength(5);
  field->SetValueWithoutNotify("truncated");
  EXPECT_EQ(field->value(), "trunc");
  EXPECT_EQ(change_count, 0);

  field->SetValue("next");
  EXPECT_EQ(change_count, 1);
  EXPECT_EQ(last_prev, "trunc");
  EXPECT_EQ(last_new, "next");
}

// --------------------------------------------------------------- Binding --

namespace {
struct Stats {
  int score = 7;
  float volume = 0.25f;
  std::string name = "Ann";
  void Reflect(Reflector& r) {
    r.Field("score", score);
    r.Field("volume", volume);
    r.Property("greeting", [this] { return mtext::Variant("Hi " + name); });
  }
};
}  // namespace

TEST(Binding, ToTargetTwoWayAndReflectedSources) {
  TestPanel t;
  Stats stats;
  auto stats_lifetime = std::make_shared<char>(0);
  t.root()->SetDataSource(ReflectedDataSource::Of(&stats, stats_lifetime));
  auto* label = t.root()->Emplace<Label>();
  label->SetBinding("text", DataBinding{"score"});
  auto* greeting = t.root()->Emplace<Label>();
  greeting->SetBinding("text", DataBinding{"greeting"});
  auto* slider = t.root()->Emplace<Slider>(0.0f, 1.0f);
  slider->SetBinding("value", DataBinding{"volume", BindingMode::kTwoWay});
  t.Update();
  EXPECT_EQ(label->text(), "7");
  EXPECT_EQ(greeting->text(), "Hi Ann");
  EXPECT_FLOAT_EQ(slider->value(), 0.25f);

  stats.score = 12;
  t.Update();
  EXPECT_EQ(label->text(), "12");

  slider->SetValue(0.75f);
  t.Update();
  EXPECT_FLOAT_EQ(stats.volume, 0.75f);

  auto bag = std::make_shared<UIDataSource>();
  bag->Set("score", 99);
  label->SetDataSource(bag);
  t.Update();
  EXPECT_EQ(label->text(), "99");

  // An expired lifetime must stop the source reading the object.
  auto expiring = std::make_shared<char>(0);
  auto source = ReflectedDataSource::Of(&stats, expiring);
  expiring.reset();
  EXPECT_FALSE(source->GetValue("score").has_value());
}

// ------------------------------------------------------------------ Mesh --

TEST(Mesh, DrawsBoxesTextAndClips) {
  TestPanel t;
  auto* box = t.root()->Emplace<VisualElement>();
  box->style().width = Length::Px(100);
  box->style().height = Length::Px(50);
  box->style().backgroundColor = Color(1, 0, 0, 1);
  box->style().SetBorderWidth(2.0f);
  box->style().SetBorderColor(Color(0, 0, 0, 1));
  box->style().SetBorderRadius(Length::Px(8));
  box->style().overflow = Overflow::kHidden;
  box->Emplace<Label>("text");
  t.Update();
  const UIDrawData& data = t.panel.drawData();
  ASSERT_FALSE(data.empty());
  EXPECT_GT(data.vertices.size(), 50u);
  EXPECT_EQ(data.target_size, glm::ivec2(800, 600));
  // Background + border share a batch; the text uses the font atlas.
  bool clipped_text = false;
  for (const auto& command : data.commands) {
    if (command.texture_id != 0 && command.clip == glm::ivec4(2, 2, 96, 46)) {
      clipped_text = true;
    }
    EXPECT_LE(command.index_offset + command.index_count, data.indices.size());
  }
  EXPECT_TRUE(clipped_text);
  for (uint32_t index : data.indices) ASSERT_LT(index, data.vertices.size());

  // Nothing changed: the mesh is not rebuilt, so it stays identical.
  const size_t before = data.vertices.size();
  t.Update();
  EXPECT_EQ(t.panel.drawData().vertices.size(), before);
}

TEST(Mesh, DefaultThemeLoads) {
  UIResources resources;
  auto theme = resources.DefaultTheme();
  ASSERT_TRUE(theme);
  EXPECT_GT(theme->rules.size(), 10u);
  Panel panel(&resources);
  auto* button = panel.visualTree()->Emplace<Button>("Hi");
  panel.Update(0.016, {400, 300});
  // The default theme gives buttons a background and a border.
  EXPECT_GT(button->resolvedStyle().backgroundColor.rgba.a, 0.0f);
  EXPECT_GT(button->resolvedStyle().borderTopWidth, 0.0f);
}

// ------------------------------------------------------------ UIDocument --

TEST(UIDocument, ShowsTheMonkeyBallHudInPlayMode) {
  const auto root =
      std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/monkey_ball";
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(root, &error)) << error;
  auto project = Project::Load(root / "monkey_ball.mproj", &error);
  ASSERT_TRUE(project) << error;
  Map map;
  ASSERT_TRUE(map.Load(root / "Content/Maps/main.mmap", &error)) << error;

  MapScene scene(project, MapScene::Mode::kPlay);
  scene.SetWidth(1280);
  scene.SetHeight(720);
  scene.Instantiate(map);
  auto* document = scene.Find("GameManager").GetComponent<UIDocument>();
  ASSERT_TRUE(document);
  ASSERT_TRUE(document->rootVisualElement());
  EXPECT_TRUE(document->rootVisualElement()->Q<Label>("score"));
  EXPECT_TRUE(document->rootVisualElement()->Q<Button>("resume"));

  scene.OnFrame(16.0);
  ASSERT_TRUE(scene.GetUIDrawData());
  EXPECT_GT(scene.GetUIDrawData()->commands.size(), 0u);
  // ScaleWithScreenSize at the reference resolution is 1:1.
  EXPECT_FLOAT_EQ(document->runtimePanel()->scale(), 1.0f);

  // Destroying the node removes its document from the panel.
  scene.Destroy(scene.Find("GameManager"));
  scene.OnFrame(16.0);
  EXPECT_EQ(document = scene.Find("GameManager").GetComponent<UIDocument>(),
            nullptr);
  EXPECT_EQ(scene.GetUI().panels().front()->visualTree()->childCount(), 0);
}

TEST(UIDocument, EditModeDoesNotBuildUI) {
  const auto root =
      std::filesystem::path(MERCURY_SOURCE_DIR) / "examples/monkey_ball";
  std::string error;
  ASSERT_TRUE(Mercury::test::CookProject(root, &error)) << error;
  auto project = Project::Load(root / "monkey_ball.mproj", &error);
  ASSERT_TRUE(project) << error;
  Map map;
  ASSERT_TRUE(map.Load(root / "Content/Maps/main.mmap", &error)) << error;
  MapScene scene(project, MapScene::Mode::kEdit);
  scene.Instantiate(map);
  auto* document = scene.Find("GameManager").GetComponent<UIDocument>();
  ASSERT_TRUE(document);
  EXPECT_EQ(document->rootVisualElement(), nullptr);
  EXPECT_EQ(scene.GetUIDrawData(), nullptr);
}

// ------------------------------------------------------- More controls --

TEST(Controls, ListViewSelectsAndScrollViewScrolls) {
  TestPanel t;
  std::vector<std::string> items;
  for (int i = 0; i < 50; i++) items.push_back("Item " + std::to_string(i));
  auto* list = t.root()->Emplace<ListView>();
  list->style().height = Length::Px(200);
  list->makeItem = [] { return std::make_unique<Label>(); };
  list->bindItem = [&](VisualElement* e, int i) {
    static_cast<Label*>(e)->SetText(items[i]);
  };
  list->SetFixedItemHeight(20);
  list->SetItemCount(static_cast<int>(items.size()));
  std::vector<int> selected;
  list->selectionChanged += [&](const std::vector<int>& s) { selected = s; };
  t.Update();
  t.Update();
  EXPECT_EQ(list->scrollView()->contentContainer()->childCount(), 50);
  EXPECT_FALSE(
      list->scrollView()->verticalScroller()->resolvedStyle().display ==
      DisplayStyle::kNone);

  Click(t, {50, 50});  // the third item
  EXPECT_EQ(list->selectedIndex(), 2);
  EXPECT_EQ(selected, std::vector<int>{2});

  UIInputFrame wheel = PointerAt({50, 50});
  UIInputEvent e;
  e.type = UIInputEvent::Type::kWheel;
  e.wheel = {0, 3};
  wheel.events.push_back(e);
  t.panel.DispatchInput(wheel);
  t.Update();
  EXPECT_GT(list->scrollView()->scrollOffset().y, 10.0f);
  // Items scrolled up under the pointer.
  Click(t, {50, 50});
  EXPECT_GT(list->selectedIndex(), 2);
}

TEST(Controls, Painter2DAndScheduler) {
  TestPanel t;
  auto* canvas = t.root()->Emplace<VisualElement>();
  canvas->style().width = Length::Px(100);
  canvas->style().height = Length::Px(100);
  int draws = 0;
  canvas->generateVisualContent = [&](MeshGenerationContext& ctx) {
    draws++;
    auto& p = ctx.painter2D();
    p.strokeColor = Color(1, 1, 1, 1);
    p.lineWidth = 4;
    p.BeginPath();
    p.Arc({50, 50}, 40, 0, 270);
    p.Stroke();
    p.fillColor = Color(1, 0, 0, 1);
    p.BeginPath();
    p.MoveTo({10, 10});
    p.LineTo({90, 10});
    p.LineTo({50, 90});
    p.ClosePath();
    p.Fill();
  };
  t.Update();
  EXPECT_EQ(draws, 1);
  EXPECT_GT(t.panel.drawData().vertices.size(), 100u);

  int ticks = 0;
  canvas->Schedule([&] { ticks++; }).Every(0.0).Until([&] {
    return ticks >= 3;
  });
  for (int i = 0; i < 5; i++) t.Update();
  EXPECT_EQ(ticks, 3);
}

TEST(Utf8, RejectsMalformedOverlongAndSurrogateSequences) {
  const std::u32string valid =
      DecodeUtf8("A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
  ASSERT_EQ(valid.size(), 4u);
  EXPECT_EQ(valid[0], U'A');
  EXPECT_EQ(valid[1], 0x00E9u);
  EXPECT_EQ(valid[2], 0x20ACu);
  EXPECT_EQ(valid[3], 0x1F600u);

  // C0 AF is an overlong '/', E0 80 AF is an overlong code point below the
  // two-byte minimum, ED A0 80 encodes a UTF-16 surrogate, and F4 90 80 80
  // is above U+10FFFF. Truncated E2 82 ends after one continuation byte.
  EXPECT_EQ(DecodeUtf8("\xC0\xAF"), std::u32string(2, 0xFFFD));
  EXPECT_EQ(DecodeUtf8("\xE0\x80\xAF"), std::u32string(1, 0xFFFD));
  EXPECT_EQ(DecodeUtf8("\xED\xA0\x80"), std::u32string(1, 0xFFFD));
  EXPECT_EQ(DecodeUtf8("\xF4\x90\x80\x80"), std::u32string(1, 0xFFFD));
  EXPECT_EQ(DecodeUtf8("\xE2\x82"), std::u32string(1, 0xFFFD));
}

// A tree built from the leaves up never has a deep parent chain at the time
// each element is added, so the depth limit has to look at the subtree being
// attached too, or a hostile builder could make a tree deep enough to overflow
// the stack when it is laid out, painted or destroyed.
TEST(Hierarchy, DepthLimitAppliesToSubtreesBuiltBottomUp) {
  auto top = std::make_unique<VisualElement>();
  int attached = 0;
  for (int i = 0; i < 5000; i++) {
    auto parent = std::make_unique<VisualElement>();
    if (!parent->Add(std::move(top))) {
      top = nullptr;
      break;
    }
    top = std::move(parent);
    attached++;
  }
  EXPECT_LT(attached, 1000);  // stopped well before 5000 levels
  EXPECT_GT(attached, 100);   // but ordinary nesting is unaffected
}

// Each ScrollView adds several real levels, so a document nested well within
// the UXML clone limit can still hit the hierarchy depth limit while being
// built. The element that is refused is gone, so cloning must stop there
// rather than carry on with a null parent.
TEST(Uxml, CloneStopsWhereTheHierarchyIsTooDeep) {
  for (int n : {126, 128, 130}) {
    std::string xml = "<UXML>";
    for (int i = 0; i < n; i++) xml += "<ScrollView>";
    xml += "<Label/>";
    for (int i = 0; i < n; i++) xml += "</ScrollView>";
    xml += "</UXML>";
    auto asset = CookUxml(xml, "ui/deep.uxml");
    if (asset) {
      UIResources resources;
      auto root = std::make_unique<VisualElement>();
      asset->CloneTree(root.get(), resources);  // must not crash
      EXPECT_GT(root->hierarchy().childCount(), 0) << n;
    } else {
      // LoadCookedUxml safely rejects trees exceeding max depth (>128).
      EXPECT_GE(n, 127) << n;
    }
  }
}

// --------------------------------------------------------- Font coverage --

TEST(Font, DefaultFontCoversUiSymbolsAndAliasesLegacyUri) {
  UIResources resources;
  auto font = resources.DefaultFont();
  ASSERT_TRUE(font);

  // Legacy Roboto-Medium URI resolves transparently to the default font.
  auto legacy = resources.LoadFont("mercury://fonts/Roboto-Medium.ttf");
  EXPECT_EQ(legacy, font);

  // Verify broad UI symbol coverage via stbtt_FindGlyphIndex (HasGlyph).
  const std::u32string required = U"◀▼▶▲←→↑↓—–•✓✕()[]{}<>…";
  for (char32_t cp : required) {
    EXPECT_TRUE(font->HasGlyph(cp))
        << "Missing glyph U+" << std::hex << static_cast<uint32_t>(cp);
  }

  TextSettings settings;
  settings.font = font.get();
  settings.size = 16.0f;
  const TextLayout layout = LayoutText("◀ ▼ ▶ —", settings);
  EXPECT_EQ(layout.glyphs.size(), 4u);
  EXPECT_GT(layout.size.x, 20.0f);
}

TEST(Font, MissingGlyphWarnsOncePerCodepointPerFont) {
  UIResources resources;
  auto font = resources.DefaultFont();
  ASSERT_TRUE(font);

  // Private Use Area codepoints absent from DejaVu Sans.
  constexpr char32_t kMissingA = 0xE123;
  constexpr char32_t kMissingB = 0xE124;
  ASSERT_FALSE(font->HasGlyph(kMissingA));
  ASSERT_FALSE(font->HasGlyph(kMissingB));

  std::vector<std::string> warnings;
  struct SinkGuard {
    ~SinkGuard() { PDebug::SetSink(nullptr); }
  } guard;
  PDebug::SetSink([&](PDebug::Level level, const std::string& msg) {
    if (level == PDebug::Level::kWarn &&
        msg.find("missing glyph") != std::string::npos) {
      warnings.push_back(msg);
    }
  });

  // Repeated calls for the same codepoint (across frames/layouts) warn once.
  for (int frame = 0; frame < 5; ++frame) {
    (void)font->Glyph(kMissingA);
  }
  TextSettings settings;
  settings.font = font.get();
  settings.size = 14.0f;
  const std::string text_a = EncodeUtf8(std::u32string(3, kMissingA));
  (void)LayoutText(text_a, settings);
  (void)LayoutText(text_a, settings);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find("U+E123"), std::string::npos);

  // A distinct missing codepoint warns once as well.
  (void)font->Glyph(kMissingB);
  (void)font->Glyph(kMissingB);
  ASSERT_EQ(warnings.size(), 2u);
  EXPECT_NE(warnings[1].find("U+E124"), std::string::npos);
}

// ------------------------------------------------------------ USS cursor --

TEST(CursorStyleTest, ParsesFormatsInheritsAndDispatchesHoverCursor) {
  auto id = FindStyleProperty("cursor");
  ASSERT_TRUE(id.has_value());
  EXPECT_EQ(*id, StylePropertyId::kCursor);

  const std::vector<std::pair<std::string, CursorStyle>> cases = {
      {"auto", CursorStyle::kAuto},
      {"default", CursorStyle::kDefault},
      {"pointer", CursorStyle::kPointer},
      {"text", CursorStyle::kText},
      {"crosshair", CursorStyle::kCrosshair},
      {"move", CursorStyle::kMove},
      {"ew-resize", CursorStyle::kEwResize},
      {"ns-resize", CursorStyle::kNsResize},
      {"nwse-resize", CursorStyle::kNwseResize},
      {"nesw-resize", CursorStyle::kNeswResize},
      {"not-allowed", CursorStyle::kNotAllowed},
  };
  for (const auto& [keyword, expected] : cases) {
    TokenList toks{{StyleToken::Type::kIdent, keyword}};
    const auto expanded = ExpandDeclaration("cursor", toks);
    ASSERT_EQ(expanded.size(), 1u) << keyword;
    EXPECT_EQ(expanded[0].id, StylePropertyId::kCursor);
    const auto parsed = ParseStyleValue(StylePropertyId::kCursor, toks);
    ASSERT_TRUE(parsed.has_value()) << keyword;
    EXPECT_EQ(std::get<int>(*parsed), static_cast<int>(expected)) << keyword;
    EXPECT_EQ(FormatStyleValue(StylePropertyId::kCursor, *parsed), keyword);
  }

  // Test inheritance, USS var() cascade, :hover cursor, and Panel hover leave.
  TestPanel t;
  t.root()->AddStyleSheet(CookStyleSheet(R"(
:root { --btn-cursor: pointer; --disabled-cursor: not-allowed; }
.clickable:hover { cursor: var(--btn-cursor); }
.blocked { cursor: var(--disabled-cursor); }
)"));

  auto* btn = t.root()->Emplace<VisualElement>();
  btn->AddToClassList("clickable");
  btn->style().width = Length::Px(100);
  btn->style().height = Length::Px(40);
  auto* child_label = btn->Emplace<Label>("Click");
  child_label->style().width = Length::Px(60);
  child_label->style().height = Length::Px(20);

  auto* blocked = t.root()->Emplace<VisualElement>();
  blocked->AddToClassList("blocked");
  blocked->style().width = Length::Px(100);
  blocked->style().height = Length::Px(40);

  auto* inline_text = t.root()->Emplace<VisualElement>();
  inline_text->SetCursor(CursorStyle::kText);
  inline_text->style().width = Length::Px(100);
  inline_text->style().height = Length::Px(40);

  std::vector<CursorStyle> changes;
  t.panel.onCursorChanged = [&](CursorStyle c) { changes.push_back(c); };
  t.Update();

  // Hovering .clickable triggers :hover -> cursor: pointer (inherited by
  // child).
  t.panel.DispatchInput(PointerAt({20, 10}));
  t.Update();
  EXPECT_EQ(btn->resolvedStyle().cursor, CursorStyle::kPointer);
  EXPECT_EQ(child_label->cursor(), CursorStyle::kPointer);
  EXPECT_EQ(t.panel.activeCursor(), CursorStyle::kPointer);

  // Moving to .blocked switches cursor to not-allowed.
  t.panel.DispatchInput(PointerAt({20, 50}));
  EXPECT_EQ(t.panel.activeCursor(), CursorStyle::kNotAllowed);

  // Moving to inline_text switches cursor to text.
  t.panel.DispatchInput(PointerAt({20, 95}));
  EXPECT_EQ(t.panel.activeCursor(), CursorStyle::kText);

  // Leaving all UI elements restores CursorStyle::kAuto.
  t.panel.DispatchInput(PointerAt({500, 500}));
  EXPECT_EQ(t.panel.activeCursor(), CursorStyle::kAuto);
  ASSERT_GE(changes.size(), 4u);
  EXPECT_EQ(changes.back(), CursorStyle::kAuto);
}

TEST(CursorStyleTest, UISystemWiresPanelHoverCursorToInputManager) {
  UISystem ui;
  ui.resources().Override("test://empty.uss", std::make_shared<StyleSheet>());
  PanelSettings settings;
  settings.theme_style_sheet = "test://empty.uss";
  Panel* panel = ui.GetPanel("main", settings);

  auto* resize_box = panel->visualTree()->Emplace<VisualElement>();
  resize_box->style().width = Length::Px(120);
  resize_box->style().height = Length::Px(60);
  resize_box->style().cursor = CursorStyle::kEwResize;
  ui.Update(1.0 / 60.0, {800, 600}, 1.0f);

  InputManager input;
  input.InjectCursorEnter(true);
  input.InjectCursorPos(40, 20);
  ui.ProcessInput(input);
  EXPECT_EQ(input.GetCurrentStandardCursor(), StandardCursor::ResizeEW);

  // Leaving the UI element resets the hardware cursor back to Arrow.
  input.InjectCursorPos(500, 500);
  ui.ProcessInput(input);
  EXPECT_EQ(input.GetCurrentStandardCursor(), StandardCursor::Arrow);
}
