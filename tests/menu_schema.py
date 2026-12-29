import json
from pathlib import Path

root = Path("scripts/.build/menu-test")
config = json.loads(Path("config/config.json").read_text())
schema = json.loads((Path("config") / config["$schema"]).read_text())
initial = json.loads((root / "initial.json").read_text())
pending = json.loads((root / "pending.json").read_text())
assert initial["version"] == 2
nodes = {node["id"]: node for node in initial["nodes"]}
assert len(nodes) == len(initial["nodes"])
renderer = nodes["renderer"]
assert renderer["type"] == "info" and renderer["title"] == "Renderer: Vulkan"
assert not renderer.get("key") and not renderer.get("options")
props = schema["properties"]
assert config["renderer"] == props["renderer"]["default"] == "vulkan"
assert props["renderer"]["enum"] == ["vulkan"]
for menu in (initial, pending):
    ids = {n["id"] for n in menu["nodes"]}
    assert not any(key.startswith("turbo") for key in ids)
    assert not ids.intersection({"restart", "sharpening"})
    assert {"active", "gpu", "vk", "fps", "measurement", "error"} <= ids
    assert "GL Turbo" not in json.dumps(menu)
for key in ("boost", "showFps", "measure", "uncapFps", "customShaders", "strictVulkan",
            "optTerrainMasks", "optMaterialCache", "optChunkSort",
            "optHideParticles", "optHideClouds", "optHideWeather", "optHideShadows", "optPauseTexAnim"):
    assert nodes[key]["type"] == "toggle"
    expected_default = key in ("boost", "optTerrainMasks", "optMaterialCache", "optChunkSort")
    assert config[key] == props[key]["default"] == expected_default
    assert nodes[key]["default_value"] == nodes[key]["current_value"] == str(config[key]).lower()
assert nodes["showFps"]["title"] == "Show FPS"
assert nodes["customShaders"]["title"] == "Custom shaders"
assert nodes["saveLog"]["type"] == "button" and nodes["saveLog"]["title"] == "Save log to Downloads"
for key in ("renderScale", "vulkanMaxTier", "optEntityCullDist"):
    assert nodes[key]["type"] == "slider_int"
    assert int(nodes[key]["min_value"]) == props[key]["minimum"]
    assert int(nodes[key]["max_value"]) == props[key]["maximum"]
    assert config[key] == props[key]["default"]
    assert nodes[key]["default_value"] == nodes[key]["current_value"] == str(config[key])
values = {n["id"]: n.get("current_value") for n in pending["nodes"]}
assert [values[k] for k in ("boost", "renderScale", "vulkanMaxTier")] == ["false", "55", "2"]
assert values["measure"] == "true" and values["strictVulkan"] == "false"
print("[PASS] Vulkan-only V2 schema, launcher defaults and slider bounds")
