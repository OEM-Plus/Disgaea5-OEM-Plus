"""The profiler's pass table (made for Replicant; Disgaea 5's still to be traced): which shaders open which of the game's passes.

Built from the shader database (shaderdb.py: reflection names of the game's shaders), so new dumps can be added and
the table made again. Prints the C++ rows for `kAnchors` in src/render/profiler.cpp:

  py tools/trace/anchors.py [--shaders <dir>] > anchors.txt

Rules (docs/RENDERER.md, pass map). A "side" pass labels only the draws and dispatches made with its own shaders;
the work after them goes back to the pass the frame had reached (SSAO's compute runs between the lights' passes,
SSR's between the shadow mask and the lights). Every other anchor opens its pass when the frame has not yet gone
past it and is ignored after that (the prepass's alpha-test shader is used by the shadow maps too). Two passes are
found by their targets in profiler.cpp, not here: the depth prepass (the frame's first draws into a depth buffer
alone) and the transparents (draws into the prepass's depth buffer after the fog, or after DOF in cutscenes).
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import shaderdb  # noqa: E402

# (label, side, rule): a rule is a set of cbuffer names (any of them), a set of hashes, or a function of the entry.
CB = "cb"
HASH = "hash"
BIND = "bind"

RULES: list[tuple[str, bool, str, object]] = [
    # Shadow maps: every vertex shader that writes a shadow map has the shadow-generate constants.
    ("kShadows", False, CB, {"SystemCbShadowGenerate", "SystemCbShadowGenerateDPS"}),
    # Linear depth (full resolution) opens the G-buffer pass: it runs right after the prepass; the sky follows.
    ("kGbuffer", False, HASH, {"9fdc4a65a16ebcfb"}),
    ("kGbuffer", False, CB, {"CbSky"}),
    # SSAO: half-resolution depth, the mask, its blurs, the apply into the lit scene; the pixel-shader SSAO.
    ("kGameAo", True, HASH, {"5481e6282645ba56", "30a0b923708cd06e", "9916b15256c095e9", "f3bb4ff6d7923370"}),
    ("kGameAo", True, CB, {"CbGenSsaoMaskCompute", "cbSsao", "CbBilateralBlur2D"}),
    # Screen-space reflections: ray march, resolve, the two blurs that read the ray map, composite.
    ("kSsr", True, CB, {"CbSsrMainCompute", "CbSsrRayResolveParam", "CbSsrCompositeParam"}),
    ("kSsr", True, BIND, "ssrRayMap"),
    # Sun shadow mask (full screen, reads the cascades and the linear depth).
    ("kShadowMask", False, HASH, {"812704433e6c7440"}),
    # Lights: tiled compute, light volumes, the full-screen ambient/sun passes that read the G-buffer.
    ("kLighting", False, CB, {"CbLightInfo", "CbSpotLight", "CbSpotLightShadow", "CbPointLightShadow",
                              "CbLightPosition", "CbPseudoLightAccumBuffer"}),
    ("kLighting", False, "gbuffer_light", None),
    # Fog (full screen) and volume fog (quarter resolution).
    ("kFog", False, CB, {"CbFog", "CbHeightFog", "CbSkyTextureFog", "CbCopyBufferSkyTextureFog"}),
    # (A side pass: a mesh drawn with fog into the scene's depth, which opens the transparents, comes before it.)
    ("kVolumeFog", True, CB, {"CbVolumeFog"}),
    ("kVolumeFog", True, HASH, {"0d364ad7dff6a7dc"}),  # its blur (its composite, 56803480eed9e65b, is shared)
    # Post, in the game's order.
    # DOF (cutscenes): before the transparents there, so its pass comes before theirs in the table's order.
    ("kDof", False, CB, {"CbDof"}),
    ("kDof", False, HASH, {"86209739063969a2", "45a215a2b7066f0c", "e1297235f103c928", "934fa77704968290"}),
    ("kVelocity", False, CB, {"CbVelocity"}),
    ("kGameMotionBlur", True, CB, {"CbTileMax", "CbReconstruction"}),
    ("kTaa", False, CB, {"CbTaa"}),
    ("kEyeAdapt", False, CB, {"CbLumaMeasure", "CbAdaptation"}),
    ("kEyeAdapt", False, HASH, {"9334475204381bcf"}),
    ("kBloom", False, CB, {"CbBloom", "CbBloomWeightedComposite", "CbLensGhost", "CbLightStreak"}),
    ("kGrading", False, CB, {"CbColorCorrection", "CbColorGrading", "CbGradationMap", "CbChromaticAberration",
                             "CbRadialBlur"}),
    ("kFxaa", False, CB, {"cbFxaaParam"}),
    ("kTonemap", False, CB, {"CbTonemap", "CbTonemapPostProcess", "CbFourPointToneCurve", "CbOETF",
                             "HDRConstants_t", "CbCalibration"}),
    ("kHud", False, CB, {"cbScene", "cbScreen"}),
    ("kOutput", False, HASH, {"07b215b57152158c"}),
]


def matches(entry: dict, kind: str, rule: object) -> bool:
    cbs = {c["name"] for c in entry.get("cbuffers", [])}
    binds = {b.get("name") for b in entry.get("bindings", [])}
    if kind == CB:
        return bool(cbs & rule)
    if kind == HASH:
        return entry["hash"] in rule
    if kind == BIND:
        return rule in binds
    if kind == "gbuffer_light":  # a full-screen light pass: the sun/sky light constants and the G-buffer as input
        return "SystemCbLight" in cbs and any(str(b).startswith("texGBuffer") for b in binds) and "CbApp" not in cbs
    raise ValueError(kind)


def build(db: dict) -> dict[str, tuple[str, bool]]:
    """hash -> (label, side). A shader that two rules name keeps the first rule's label."""
    out: dict[str, tuple[str, bool]] = {}
    for label, side, kind, rule in RULES:
        for h, entry in db.items():
            if h not in out and matches(entry, kind, rule):
                out[h] = (label, side)
    return out


def main() -> None:
    shader_dir = None
    if "--shaders" in sys.argv:
        shader_dir = pathlib.Path(sys.argv[sys.argv.index("--shaders") + 1])
    db = shaderdb.load(shader_dir) if shader_dir else shaderdb.load()
    table = build(db)
    order = [r[0] for r in RULES]
    rows = sorted(table.items(), key=lambda kv: (order.index(kv[1][0]), db[kv[0]]["stage"], kv[0]))
    for h, (label, side) in rows:
        cls = f"Side({label})" if side else label
        print(f"    {{0x{h}, {cls}}},  // {db[h]['stage']}")
    print(f"// {len(rows)} shaders", file=sys.stderr)


if __name__ == "__main__":
    main()
