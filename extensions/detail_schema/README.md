# verySL Extension: `detail_schema` (Renderer-Agnostic Detail Presentation)

Optional upper-layer extension built on `verySL` text/model. It keeps **data/wire schema** and
**editor presentation schema** separate: a `.vsl` type can declare fields, while one or more
`DetailSchema` overlays describe how those fields appear in an Inspector / property panel.

## Files

- `profiles/detail_schema.vsl` — `DetailSchema`, `DetailGroup`, `DetailField`, `#[Detail{...}]` metadata.
- `include/vsl/ext/detail_schema/detail_projector.hpp` — `DetailRegistry`, `DetailTree`,
  `DetailFieldView`, `DetailGroupView`, JSON projection.
- `src/detail_projector.cpp` — schema loading, inherited fields, Overlay precedence,
  `EditCondition` evaluation, enum/clamp/read-only projection.
- `tests/test_detail_schema.cpp` — type schema + multi-view overlay + edit-condition + JSON.

## API shape

```cpp
vsl::ext::detail_schema::DetailRegistry reg;
reg.load_type_schema(type_vsl, err);
reg.load_detail_schema(detail_vsl, err);

vsl::ext::detail_schema::ProjectOptions opts;
opts.view_name = "default";
opts.is_template_context = false;

DetailTree tree = reg.project("MyStruct", &instance_model, opts);
std::string json = detail_tree_to_json(tree);
```

## Build / test

```bash
cmake -S . -B build -DVSL_BUILD_EXTENSIONS=ON
cmake --build build --target test_detail_schema
cd build && ctest -R vsl_ext_detail_schema --output-on-failure
```

The extension is optional (`VSL_BUILD_EXTENSIONS=ON`) and is not installed by the core
`verySL` package; it is a consumer of `vsl_text` / `vsl_model`, not an L0–L5 core change.
