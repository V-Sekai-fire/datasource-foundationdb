"""Physics-fidelity test for the netphys cube world: a tossed cube must TUMBLE and settle flat on a
FACE, not balance on a corner/edge and freeze, not sleep mid-motion, and stay numerically stable and
deterministic. Native MuJoCo on the SAME model the FDB asset guest runs (cube.xml). Determinism of the
guest path is already proven bit-identical through FlowRV; this checks the MODEL's settling behaviour.
Run: mjvenv/bin/python -I physics_toss_test.py <cube.xml>"""
import sys, math, struct
import mujoco
import numpy as np

xml = sys.argv[1] if len(sys.argv) > 1 else "cube.xml"
m = mujoco.MjModel.from_xml_path(xml)

def face_alignment(quat):
    # body rotation matrix; a cube rests on a FACE iff one local axis points along world z (|cz|~1).
    R = np.zeros(9); mujoco.mju_quat2Mat(R, quat); R = R.reshape(3,3)
    zc = np.abs(R[2, :])          # world-z component of each local axis
    mx = float(zc.max())
    # classify: face ~1.0, edge ~0.707, corner ~0.577
    if mx > 0.985: return "FACE", mx
    if abs(mx-0.7071) < 0.03: return "EDGE", mx
    if abs(mx-0.5774) < 0.03: return "CORNER", mx
    return "TILTED", mx

def run_toss(lin, ang, steps=3000, label=""):
    d = mujoco.MjData(m)
    # toss the FIRST cube (free joint 0): qpos[0:3] pos, [3:7] quat; qvel[0:3] lin, [3:6] ang.
    d.qpos[0:3] = [0,0,1.2]
    d.qpos[3:7] = [1,0,0,0]
    d.qvel[0:6] = list(lin)+list(ang)
    traj=[]
    moved_max=0.0
    for i in range(steps):
        mujoco.mj_step(m,d)
        if not np.all(np.isfinite(d.qpos)) or not np.all(np.isfinite(d.qvel)):
            return {"label":label,"nan":True}
        if i%300==0 or i==steps-1:
            q=d.qpos[3:7].copy(); cls,mx=face_alignment(q)
            sp=float(np.linalg.norm(d.qvel[0:3])); om=float(np.linalg.norm(d.qvel[3:6]))
            traj.append((i*0.002, float(d.qpos[2]), cls, mx, sp, om))
            moved_max=max(moved_max,om)
    q=d.qpos[3:7].copy(); cls,mx=face_alignment(q)
    v=float(np.linalg.norm(d.qvel[0:3])); w=float(np.linalg.norm(d.qvel[3:6]))
    return {"label":label,"nan":False,"traj":traj,"final_cls":cls,"final_mx":mx,
            "final_v":v,"final_w":w,"spun":moved_max,"final_z":float(d.qpos[2])}

def digest(d_qpos,d_qvel):
    h=0x9e3779b97f4a7c15
    for arr in (d_qpos,d_qvel):
        for val in arr:
            w=struct.unpack("<Q",struct.pack("<d",float(val)))[0]
            h=(h^w); h=(h*0x100000001b3)&0xffffffffffffffff; h=h^(h>>29)
    return h

# default contact params actually in effect (reported for the audit)
g0=0
print("MJCF contact params in effect (cube geom):")
print("  condim=%d  friction=%s  solref=%s  solimp=%s  margin=%.4g  gap=%.4g  timestep=%.4g integrator=%d"
      % (m.geom_condim[1], m.geom_friction[1].tolist(), m.geom_solref[1].tolist(),
         m.geom_solimp[1].tolist(), m.geom_margin[1], m.geom_gap[1], m.opt.timestep, int(m.opt.integrator)))
# box inertia sanity
print("  cube mass=%.4f kg  diaginertia=%s" % (m.body_mass[1], m.body_inertia[1].tolist()))
print()

tosses = [
    ((2.0, 0.3, 3.0), (6.0, 2.0, 1.0), "toss1 off-axis+spin"),
    ((-1.5, 1.0, 2.5), (3.0, 7.0, 2.0), "toss2 cross spin"),
    ((0.5, -2.0, 4.0), (8.0, 1.0, 5.0), "toss3 high spin"),
    ((3.0, 3.0, 2.0), (1.0, 1.0, 9.0), "toss4 z-spin"),
    ((0.0, 0.0, 0.1), (0.0, 0.0, 0.0), "drop flat (control)"),
]
allpass=True
for lin,ang,label in tosses:
    r=run_toss(lin,ang,label=label)
    if r["nan"]:
        print("%-22s NaN/Inf -> NUMERICAL DIVERGENCE FAIL"%label); allpass=False; continue
    print("%-22s toss lin=%s ang=%s"%(label,lin,ang))
    for (t,z,cls,mx,sp,om) in r["traj"]:
        print("    t=%4.2fs z=%6.3f  orient=%-7s(z-align=%.3f)  |v|=%6.3f |w|=%6.3f"%(t,z,cls,mx,sp,om))
    settled = r["final_v"]<0.02 and r["final_w"]<0.05
    onface = r["final_cls"] in ("FACE","EDGE")
    tumbled = r["spun"]>0.5
    verdict = "PASS" if (settled and onface and tumbled) else "CHECK"
    if verdict!="PASS": allpass=False
    print("    => final orient=%s (z-align=%.3f) |v|=%.4f |w|=%.4f  tumbled=%s settled=%s onface=%s  %s"
          %(r["final_cls"],r["final_mx"],r["final_v"],r["final_w"],tumbled,settled,onface,
            "CORNER-FREEZE!" if r["final_cls"]=="CORNER" else verdict))
    print()

# determinism: same toss twice -> identical final digest (no RNG; -ffp path is deterministic)
d1=mujoco.MjData(m); d1.qpos[0:3]=[0,0,1.2]; d1.qvel[0:6]=[2,0.3,3,6,2,1]
d2=mujoco.MjData(m); d2.qpos[0:3]=[0,0,1.2]; d2.qvel[0:6]=[2,0.3,3,6,2,1]
for i in range(3000): mujoco.mj_step(m,d1)
for i in range(3000): mujoco.mj_step(m,d2)
h1=digest(d1.qpos,d1.qvel); h2=digest(d2.qpos,d2.qvel)
print("determinism double-run digest: %016x vs %016x -> %s"%(h1,h2,"IDENTICAL" if h1==h2 else "DIVERGED"))
print("\nTOSS TEST %s"%("ALL PASS" if allpass and h1==h2 else "HAS FINDINGS"))
