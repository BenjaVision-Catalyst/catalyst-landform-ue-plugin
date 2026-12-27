#!/usr/bin/env python3
"""Generate an isolated UE 5.8.4 or 5.9.0 Nanite shader overlay. Engine/vendor files are read-only."""
import argparse,hashlib,json,shutil
from pathlib import Path

CLUSTER='NaniteClusterCulling.usf'
INSTANCE='NaniteInstanceCulling.usf'
HIERARCHY='NaniteInstanceHierarchyCulling.usf'
SPLIT='NaniteSplit.usf'
RASTER='NaniteRasterizer.usf'
DEFORM='NaniteVertexDeformation.ush'
FACTORY='NaniteVertexFactory.ush'
# Filled from the qualified installed UE 5.8.4 source; no engine source is distributed.
QUALIFIED={'NaniteClusterCulling.usf': 'f0b346d438bdb6341dbf7c2c1f22eea128ec317906ac1cef1a0abf52cac1d4e3', 'NaniteInstanceCulling.usf': 'f214ee73b1270693035a1d03f1ea4d15c39fc20e228ca718f42c0e80c8d4654a', 'NaniteSplit.usf':'70ead0045a88b225dfcc9120f5c12f08da57700f98a3c997b0df5e4c403a3a9a'}
QUALIFIED[HIERARCHY]='2dfadc8ee7903405120b35ae09cacbe2fb130018d3defe56d374ffed19917e86'
QUALIFIED.update({RASTER:'dcaacb83fa783de248fdc9520f735807c2800a3136407bfe19d9b6a80b871094',DEFORM:'3a84d28118722010935fff299b366727d7c6ba698f215bdbc337ef0f522d293d',FACTORY:'3e90b65214073e5b4ef95caa506b9c6fe47bfc32e3cadb2b7fcac5a33540e947'})

UE59 = {'NaniteClusterCulling.usf': 'd9474321f8feb80e5d995004dce45ffe4ff75e030f8413dc7bbaf3b0102cc13b', 'NaniteInstanceCulling.usf': '6e7aec30e794c877dbfbae6603a5ef088b2e6a9786c7301837c06fe6da8b5da9', 'NaniteSplit.usf': '72dfc4a9a4fc9603d60edcfb3aa693f9b6792e21652e486c5167631dd7a29663', 'NaniteInstanceHierarchyCulling.usf': 'b370cc2ed2567f19cb82924c16792f544091776c6f5c603f942edecd991ce61d', 'NaniteRasterizer.usf': '48b30117b61050f9bfc9ef3cce53880f1a1b4d6198770aaacca2dce153b4f0a5', 'NaniteVertexDeformation.ush': '08a843897d8150f6eb702fb550007dfb3de71f36422cb1e8e6173db6bc7e33ed', 'NaniteVertexFactory.ush': 'b71e203be4d2b11f2eb93db49aa9e202141d4192113ef342bf66a0853d2a1b12'}

# ApplyVoxelShaderHooks resolves the project mapping before the engine path.
# Accept only the exact before/after pair for Voxel dev fe0820948 on UE 5.9.0.
VOXEL_59 = {
    'NaniteRasterizationCommon.ush': (
        'fa50e4719ffbb1ad35f5f50b8c725c9fd2552eabb908ad521339275b567aef5f',
        '1ea1229bc1d11386cf40f45003d94e9385109e4e030547c8bf50d87d5a67e03f'),
    FACTORY: (
        '4481e881d228b17f93bf350a153438a69ef13c42535caef163f86ea5411ed42e',
        '65a53a417a25d52e5606b370bb81d2a0d332630d731a13c45db4ef53ad249edf'),
}

def digest(data):return hashlib.sha256(data).hexdigest()
def patched(name,data):
    s=data.decode();newline='\r\n' if '\r\n' in s else '\n';s=s.replace('\r\n','\n')
    if name==CLUSTER:
        anchor='#define NANITE_DEPTH_BUCKETING\tNANITE_EXTENDED_VISIBLE_CLUSTERS'
        assert s.count(anchor)==1
        s=s.replace(anchor,'#include "/Plugin/CatalystLandform/Private/CLNaniteProjection.ush"\n\n'+anchor)
        project='\tCLNaniteProjectNode(PrimitiveData, InstanceData, Bounds);'
        # UE 5.9 compiles two culling kernels. Stationary instances can
        # move to the simple kernel without changing their projection.
        # Both must project the bounds used by node and cluster tests.
        end='#endif // NANITE_CULLING_COMPLEX\n}'
        if digest(data)==UE59[CLUSTER]:
            assert s.count(end)==1
            s=s.replace(end,'#endif // NANITE_CULLING_COMPLEX\n'+project+'\n}')
        else:
            anchor='#if SUPPORT_FIRST_PERSON_RENDERING'
            assert s.count(anchor)==1
            s=s.replace(anchor,project+'\n\n'+anchor)
    elif name==INSTANCE:
        anchor='\t\tconst float3 LocalBoundsCenter = InstanceData.LocalBoundsCenter;\n\t\tconst float3 LocalBoundsExtent = InstanceData.LocalBoundsExtent;'
        assert s.count(anchor)==1
        s=s.replace(anchor,'\t\tfloat3 LocalBoundsCenter = InstanceData.LocalBoundsCenter;\n\t\tfloat3 LocalBoundsExtent = InstanceData.LocalBoundsExtent;\n\t\tif (PrimitiveData.CustomPrimitiveData[2].w == 9137.0f) { LocalBoundsCenter = PrimitiveData.CustomPrimitiveData[3].xyz; LocalBoundsExtent = PrimitiveData.CustomPrimitiveData[4].xyz; }\n\t\tCLNaniteProjectBox(PrimitiveData, InstanceData, LocalBoundsCenter, LocalBoundsExtent);')
        # FNodeCullingBounds is defined by NaniteCullingCommon before this include.
        anchor='#include "NaniteCullingCommon.ush"'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n#include "/Plugin/CatalystLandform/Private/CLNaniteProjection.ush"')
    elif name==HIERARCHY:
        anchor='#include "NaniteHZBCull.ush"'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n#include "/Plugin/CatalystLandform/Private/CLNaniteProjectedChunk.ush"')
        anchor='\tFAabb CellRelativeBounds = ChunkAttributes.Aabb;'
        assert s.count(anchor)==1
        # Spatial hash chunks retain canonical instance bounds. A projected member
        # invalidates that coarse test, including its screen rectangle/VSM pages.
        # Submit the chunk to the existing projected per-instance tests instead.
        code='\tif(CLChunkNeedsProjectedInstanceTests(ChunkId))\n\t{\n\t\tuint CLViews=ViewDrawGroup.NumViews>=32u?~0u:((1u<<ViewDrawGroup.NumViews)-1u);\n#if CULLING_PASS == CULLING_PASS_OCCLUSION_POST\n\t\tCLViews &= InOccludedViewMask;\n#endif\n\t\tif(CLViews!=0u) AppendInstanceCullingWorkGroup(ChunkId,ViewGroupId,CLViews,bIsStaticSceneGeometry);\n\t\treturn;\n\t}\n\n'
        s=s.replace(anchor,code+anchor)
    elif name==SPLIT:
        anchor='#include "NaniteCullingCommon.ush"'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n#include "/Plugin/CatalystLandform/Private/CLNaniteProjection.ush"')
        anchor='\t// TODO: Handle PrimitiveData.MaxWPOExtent?'
        assert s.count(anchor)==1
        # Match raster-domain geometry before interpolation/displacement. Previous
        # positions join the culling envelope because projection moves without
        # changing the native instance transform used by temporal HZB tests.
        s=s.replace(anchor,'\tfloat3 CLPreviousPositions[3];\n\tif (CLHasProjection(PrimitiveData))\n\t{\n\t\tUNROLL\n\t\tfor (int CLVertex=0; CLVertex<3; ++CLVertex)\n\t\t{\n\t\t\tCLPreviousPositions[CLVertex]=CLNaniteProjectLocalPosition(PrimitiveData,InstanceData,Verts[CLVertex].Position,true);\n\t\t\tVerts[CLVertex].Position=CLNaniteProjectLocalPosition(PrimitiveData,InstanceData,Verts[CLVertex].Position,false);\n\t\t}\n\t}\n\n'+anchor)
        anchor='\t\tBoundsMax = max( BoundsMax, PointPostDeform );'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n\t\tif (CLHasProjection(PrimitiveData))\n\t\t{\n\t\t\tconst float3 PreviousPoint=CLPreviousPositions[0]*Patch.Barycentrics[i].x+CLPreviousPositions[1]*Patch.Barycentrics[i].y+CLPreviousPositions[2]*Patch.Barycentrics[i].z;\n\t\t\tBoundsMin=min(BoundsMin,PreviousPoint);BoundsMax=max(BoundsMax,PreviousPoint);\n\t\t}')
        anchor='\tBoundsExtent += GetLocalMaxWPOExtent( PrimitiveData, InstanceData, bWPOEnabled );'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n\tif (CLHasProjection(PrimitiveData)) BoundsExtent += mul((PrimitiveData.CustomPrimitiveData[2].x*2.e-6f).xxx,abs((float3x3)DFHackToFloat(InstanceData.WorldToLocal)));')
    elif name==RASTER:
        # One composed transform controls brick bounds, inverse rays and depth.
        anchor='\t\tconst float4x3 SkinningTransform4x3 = SampleVoxelPerBrickSkinningTransform( InstanceData, SkinningHeader, Brick );'
        assert s.count(anchor)==1
        s=s.replace(anchor,'\t\tfloat4x3 SkinningTransform4x3 = SampleVoxelPerBrickSkinningTransform( InstanceData, SkinningHeader, Brick );\n\t#else\n\t\tfloat4x3 SkinningTransform4x3 = CLVoxelIdentity();\n\t#endif\n\t\tSkinningTransform4x3 = CLVoxelProjectTransform(GetPrimitiveData(InstanceData.PrimitiveId),InstanceData,LocalVoxelBoundsCenter*Cluster.LODError,SkinningTransform4x3,false);\n\t\t{')
        anchor='\t#endif\n\t\tBrick_RayBase.Origin -= LocalVoxelPosition;'
        assert s.count(anchor)==1
        s=s.replace(anchor,'\t\t}\n\t\tBrick_RayBase.Origin -= LocalVoxelPosition;')
    elif name==DEFORM:
        anchor='ENCODED_VELOCITY_TYPE CalculateNaniteVelocity('
        assert s.count(anchor)==1
        s=s.replace(anchor,'#include "/Plugin/CatalystLandform/Private/CLNaniteVoxelProjection.ush"\n\n'+anchor)
        anchor='\tconst bool bOutputVelocity = !bWPOEnabled'
        assert s.count(anchor)==1
        s=s.replace(anchor,'\tconst FPrimitiveSceneData CLPrimitive=GetPrimitiveData(InstanceData.PrimitiveId);\n\tif(Cluster.bVoxel&&CLVoxelProjected(CLPrimitive)) return CLVoxelVelocity(NaniteView,CLPrimitive,InstanceData,Cluster,VisibleCluster,SvPosition,TriIndex);\n'+anchor)
        anchor='\tFBrick Brick\t\t\t\t= DecodeBrick(Cluster, BrickIndex);'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n\tif(CLVoxelProjected(PrimitiveData)) return CLVoxelReconstruct(PrimitiveData,InstanceData,InstanceViewData,VisibleCluster,Cluster,Brick,LocalPos);')
    elif name==FACTORY:
        anchor='\tbool bEvaluateWPO = true;'
        assert s.count(anchor)==1
        # Voxel bins are fixed-function. Deferred material evaluation still needs
        # the Landform offset once, from reconstructed canonical source positions.
        anchor='\tbool bEvaluateWPO = true;\n#if !ALWAYS_EVALUATE_WORLD_POSITION_OFFSET\n\tbEvaluateWPO &= (VisibleCluster.Flags & NANITE_CULLING_FLAG_ENABLE_WPO) != 0;\n#endif'
        assert s.count(anchor)==1
        s=s.replace(anchor,anchor+'\n\tif(Cluster.bVoxel&&CLVoxelProjected(PrimitiveData)) bEvaluateWPO=true;')
    return s.replace('\n',newline).encode()

def stage(project,engine):
    version=json.loads((engine/'Engine/Build/Build.version').read_text())
    release = (version['MajorVersion'], version['MinorVersion'], version['PatchVersion'])
    pins = {(5,8,4): QUALIFIED, (5,9,0): UE59}.get(release)
    if not pins: raise ValueError(f'Unsupported engine version {release}')
    source=engine/'Engine/Shaders/Private/Nanite'
    for name,sha in pins.items():
        if digest((source/name).read_bytes())!=sha:raise ValueError('Unknown engine shader: '+name)
    # Validate every modification before creating any output.
    changes={name:patched(name,(source/name).read_bytes()) for name in pins}
    target=project/'Saved/NaniteProjection/EngineShaders/Nanite'
    manifest_path=target.parent.parent/'manifest.json'
    if target.exists():
        if not manifest_path.is_file():raise ValueError('Refusing to replace an unmanaged shader overlay')
        previous=json.loads(manifest_path.read_text())
        expected=previous.get('output_sha256')
        if expected is None:
            expected={p.relative_to(source).as_posix():digest(p.read_bytes()) for p in source.rglob('*') if p.is_file()}
            expected.update(previous['patched_sha256'])
            expected['CLProjectionOverlayMarker.ush']=digest(b'#define CL_NANITE_PROJECTION_OVERLAY_VERSION 1\n')
        actual={p.relative_to(target).as_posix():digest(p.read_bytes()) for p in target.rglob('*') if p.is_file()}
        if release == (5,9,0) and all(actual.get(n) == after for n, (_, after) in VOXEL_59.items()):
            for name, (before, after) in VOXEL_59.items():
                clean = changes.get(name, (source/name).read_bytes())
                if digest(clean) != before or expected.get(name) not in (before, after):
                    raise ValueError('Incompatible Voxel shader overlay: ' + name)
                expected[name] = after
                changes[name] = (target/name).read_bytes()
        if actual!=expected:raise ValueError('Unrelated edits in generated overlay; no files written')
        shutil.rmtree(target)
    shutil.copytree(source,target)
    for name,data in changes.items():(target/name).write_bytes(data)
    (target/'CLProjectionOverlayMarker.ush').write_text('#define CL_NANITE_PROJECTION_OVERLAY_VERSION 3\n')
    manifest=dict(overlay_version=3,engine_version='.'.join(map(str,release)),original_sha256=pins,patched_sha256={n:digest(d) for n,d in changes.items()})
    manifest['output_sha256']={p.relative_to(target).as_posix():digest(p.read_bytes()) for p in sorted(target.rglob('*')) if p.is_file()}
    (target.parent.parent/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    return manifest
if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--project',type=Path,required=True);parser.add_argument('--engine',type=Path,required=True);args=parser.parse_args()
    result=stage(args.project,args.engine);print(json.dumps({k:v for k,v in result.items() if k!="output_sha256"},indent=2))
