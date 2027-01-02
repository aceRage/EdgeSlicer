cmake_minimum_required(VERSION 3.13)
project(libslic3r)

include(PrecompiledHeader)

if(NOT DEFINED ORCA_CHECK_GCODE_PLACEHOLDERS)
    set(ORCA_CHECK_GCODE_PLACEHOLDERS "0")
endif()

if (MINGW)
    add_compile_options(-Wa,-mbig-obj)
endif ()

set(OpenVDBUtils_SOURCES "")
if (TARGET OpenVDB::openvdb)
    set(OpenVDBUtils_SOURCES OpenVDBUtils.cpp OpenVDBUtils.hpp MeshRepair.hpp)
else()
    # Ultra: without OpenVDB the voxel operations still have to LINK, so the GUI can
    # ask voxel_ops_available() and hide "Round all edges" instead of offering an
    # entry that can only ever fail. See MeshRepairStub.cpp.
    set(OpenVDBUtils_SOURCES MeshRepairStub.cpp MeshRepair.hpp)
endif()

option(BUILD_SHARED_LIBS "Build shared libs" OFF)

set(lisbslic3r_sources
    AABBMesh.cpp
    AABBMesh.hpp
    AABBTreeIndirect.hpp
    AABBTreeLines.hpp
    Algorithm/LineSplit.cpp
    Algorithm/LineSplit.hpp
    Algorithm/RegionExpansion.cpp
    Algorithm/RegionExpansion.hpp
    AnyPtr.hpp
    AgentTestMode.cpp
    AgentTestMode.hpp
    AppConfig.cpp
    AppConfig.hpp
    AsciiCtype.hpp
    BambuConfigCompat.cpp
    BambuConfigCompat.hpp
    PresetQuarantine.cpp
    PresetQuarantine.hpp
    Arachne/BeadingStrategy/BeadingStrategy.cpp
    Arachne/BeadingStrategy/BeadingStrategyFactory.cpp
    Arachne/BeadingStrategy/BeadingStrategyFactory.hpp
    Arachne/BeadingStrategy/BeadingStrategy.hpp
    Arachne/BeadingStrategy/DistributedBeadingStrategy.cpp
    Arachne/BeadingStrategy/DistributedBeadingStrategy.hpp
    Arachne/BeadingStrategy/LimitedBeadingStrategy.cpp
    Arachne/BeadingStrategy/LimitedBeadingStrategy.hpp
    Arachne/BeadingStrategy/OuterWallInsetBeadingStrategy.cpp
    Arachne/BeadingStrategy/OuterWallInsetBeadingStrategy.hpp
    Arachne/BeadingStrategy/RedistributeBeadingStrategy.cpp
    Arachne/BeadingStrategy/RedistributeBeadingStrategy.hpp
    Arachne/BeadingStrategy/WideningBeadingStrategy.cpp
    Arachne/BeadingStrategy/WideningBeadingStrategy.hpp
    Arachne/SkeletalTrapezoidation.cpp
    Arachne/SkeletalTrapezoidationEdge.hpp
    Arachne/SkeletalTrapezoidationGraph.cpp
    Arachne/SkeletalTrapezoidationGraph.hpp
    Arachne/SkeletalTrapezoidation.hpp
    Arachne/SkeletalTrapezoidationJoint.hpp
    Arachne/utils/ExtrusionJunction.hpp
    Arachne/utils/ExtrusionLine.cpp
    Arachne/utils/ExtrusionLine.hpp
    Arachne/utils/HalfEdgeGraph.hpp
    Arachne/utils/HalfEdge.hpp
    Arachne/utils/HalfEdgeNode.hpp
    Arachne/utils/PolygonsPointIndex.hpp
    Arachne/utils/PolygonsSegmentIndex.hpp
    Arachne/utils/PolylineStitcher.cpp
    Arachne/utils/PolylineStitcher.hpp
    Arachne/utils/SparseGrid.hpp
    Arachne/utils/SparseLineGrid.hpp
    Arachne/utils/SparsePointGrid.hpp
    Arachne/utils/SquareGrid.cpp
    Arachne/utils/SquareGrid.hpp
    Arachne/WallToolPaths.cpp
    Arachne/WallToolPaths.hpp
    ArcFitter.cpp
    ArcFitter.hpp
    Arrange.cpp
    Arrange.hpp
    BlacklistedLibraryCheck.cpp
    BlacklistedLibraryCheck.hpp
    BoundingBox.cpp
    BoundingBox.hpp
    BridgeDetector.cpp
    BridgeDetector.hpp
    Brim.cpp
    BrimEarsPoint.hpp
    Brim.hpp
    BrimSkirtReach.cpp
    BrimSkirtReach.hpp
    WallSampleIndex.cpp
    WallSampleIndex.hpp
    BrimFilament.cpp
    BrimFilament.hpp
    PaintDepth.cpp
    PaintDepth.hpp
    PaintSplit.cpp
    PaintSplit.hpp
    PaintSplitEngine.cpp
    PaintSplitEngine.hpp
    PaintSplitField.cpp
    PaintSplitInternal.hpp
    PaintSplitPreview.cpp
    PaintSplitPreview.hpp
    PaintSplitWorkerClient.cpp
    PaintSplitWorkerClient.hpp
    PaintTransfer.cpp
    PaintTransfer.hpp
    RepairPaint.cpp
    RepairPaint.hpp
    PaintWire.cpp
    PaintWire.hpp
    ColorSplit.cpp
    ColorSplit.hpp
    ImageFill.cpp
    FlexiJoint.cpp
    FlexiJoint.hpp
    PushFit.cpp
    PushFit.hpp
    TacJoint.cpp
    TacJoint.hpp
    TacJointBoolean.hpp
    ImageFill.hpp
    RealisticRenderSettings.cpp
    RealisticRenderSettings.hpp
    RealisticEnvMaps.cpp
    RealisticEnvMaps.hpp
    Showcase/ShowcaseScene.cpp
    Showcase/ShowcaseSurfaceColours.cpp
    Showcase/ShowcaseSurfaceColours.hpp
    Showcase/ShowcaseScene.hpp
    Showcase/ShowcaseAssets.cpp
    Showcase/ShowcaseAssets.hpp
    Showcase/ShowcaseHdr.cpp
    Showcase/ShowcaseHdr.hpp
    Showcase/ShowcaseHdriLibrary.cpp
    Showcase/ShowcaseHdriLibrary.hpp
    Showcase/ShowcaseLens.cpp
    Showcase/ShowcaseLens.hpp
    Showcase/ShowcasePanelRules.hpp
    Showcase/ShowcaseCallouts.cpp
    Showcase/ShowcaseCallouts.hpp
    Showcase/ShowcaseMaterial.cpp
    Showcase/ShowcaseMaterial.hpp
    Showcase/ShowcaseMaterialGlsl.cpp
    Showcase/ShowcaseMaterialGlsl.hpp
    Showcase/MultiColourFilament.cpp
    Showcase/MultiColourFilament.hpp
    Showcase/MultiColourGlsl.cpp
    Showcase/MultiColourGlsl.hpp
    Showcase/GlowFilament.cpp
    Showcase/GlowFilament.hpp
    Showcase/ShowcaseTone.cpp
    Showcase/ShowcaseTone.hpp
    Showcase/ShowcaseWebP.cpp
    Showcase/ShowcaseWebP.hpp
    Showcase/ShowcaseVideo.cpp
    Showcase/ShowcaseVideo.hpp
    Showcase/ShowcaseEncoder.cpp
    Showcase/ShowcaseEncoder.hpp
    Showcase/ShowcasePath.cpp
    Showcase/ShowcasePath.hpp
    Showcase/ShowcaseRenderCli.cpp
    Showcase/ShowcaseRenderCli.hpp
    Showcase/ShowcaseBlender.cpp
    Showcase/ShowcaseBlender.hpp
    Showcase/ShowcaseGltf.cpp
    Showcase/ShowcaseGltf.hpp
    Showcase/ShowcaseTubes.cpp
    Showcase/ShowcaseTubes.hpp
    ImageRowWalls.cpp
    ImageRowWalls.hpp
    ColorSplitInternal.hpp
    ColorSplitPartition.cpp
    ColorSplitShell.cpp
    BuildVolume.cpp
    BuildVolume.hpp
    ExtruderAreas.cpp
    ExtruderAreas.hpp
    SplitLabels.cpp
    SplitToVolume.cpp
    SplitToVolume.hpp
    calib.cpp
    calib.hpp
    Circle.cpp
    Circle.hpp
    ClipperUtils.cpp
    ClipperUtils.hpp
    ClipperZUtils.cpp
    ClipperZUtils.hpp
    Color.cpp
    Color.hpp
    Config.cpp
    Config.hpp
    ConnectedBodies.cpp
    ConnectedBodies.hpp
    CustomGCode.cpp
    CustomGCode.hpp
    CustomModels.cpp
    CustomModels.hpp
    DataDirMigration.cpp
    DataDirMigration.hpp
    CutUtils.cpp
    CutUtils.hpp
    CurvedCut.cpp
    CurvedCut.hpp
    DrawCut.cpp
    DrawCut.hpp
    CutRecipe.cpp
    CutRecipe.hpp
    HeightColourPattern.cpp
    HeightColourPattern.hpp
    HeightPatternInput.cpp
    HeightPatternInput.hpp
    EdgeGrid.cpp
    EdgeGrid.hpp
    ElephantFootCompensation.cpp
    ElephantFootCompensation.hpp
    Emboss.cpp
    Emboss.hpp
    EmbossShape.hpp
    EmbossBend.cpp
    EmbossBend.hpp
    EmbossBendSurface.cpp
    EmbossBendSurface.hpp
    InlineShapes.cpp
    InlineShapes.hpp
    InlineShapeTable.hpp
    FontFallback.cpp
    FontFallback.hpp
    Barcode.cpp
    Barcode.hpp
    CodeEmboss.cpp
    CodeEmboss.hpp
    ImageTrace.cpp
    ImageTrace.hpp
    OutlineObjects.cpp
    OutlineObjects.hpp
    ImageObjectRecipe.cpp
    ImageObjectRecipe.hpp
    MeshPreview.cpp
    MeshPreview.hpp
    SimpleShape.cpp
    SimpleShape.hpp
    enum_bitmask.hpp
    Execution/Execution.hpp
    Execution/ExecutionSeq.hpp
    Execution/ExecutionTBB.hpp
    ExPolygon.cpp
    ExPolygon.hpp
    ExPolygonSerialize.hpp
    ExPolygonsIndex.cpp
    ExPolygonsIndex.hpp
    CostEstimate.cpp
    CostEstimate.hpp
    CostOverrides.cpp
    CostOverrides.hpp
    CostPricing.cpp
    CostPricing.hpp
    Extruder.cpp
    Extruder.hpp
    ExtrusionEntityCollection.cpp
    ExtrusionEntityCollection.hpp
    ContourZ.cpp
    CurveModel.cpp
    CurveModel.hpp
    ContourZ.hpp
    CurvedTops.cpp
    CurvedTops.hpp
    HeadClearance.cpp
    HeadClearance.hpp
    ExtrusionEntity.cpp
    ExtrusionEntity.hpp
    ExtrusionSimulator.cpp
    ExtrusionSimulator.hpp
    FaceDetector.cpp
    FaceDetector.hpp
    Feature/FuzzySkin/FuzzySkin.cpp
    Feature/FuzzySkin/FuzzySkin.hpp
    Feature/Interlocking/InterlockingGenerator.cpp
    Feature/Interlocking/InterlockingGenerator.hpp
    Feature/Interlocking/VoxelUtils.cpp
    Feature/Interlocking/VoxelUtils.hpp
    FileParserError.hpp
    AllowlistManager.cpp
    AlignMath.hpp
    AllowlistManager.hpp
    FilamentColorLibrary.cpp
    FilamentColorLibrary.hpp
    FilamentHotBedNozzleRules.cpp
    FilamentHotBedNozzleRules.hpp
    FillBedPack.cpp
    FillBedPack.hpp
    Airbrush/AirbrushBake.cpp
    Airbrush/AirbrushBake.hpp
    Airbrush/AirbrushField.cpp
    Airbrush/AirbrushField.hpp
    Airbrush/AirbrushProcedural.cpp
    Airbrush/AirbrushProcedural.hpp
    Airbrush/AirbrushSession.cpp
    Airbrush/AirbrushSession.hpp
    Airbrush/BlueNoise.cpp
    Airbrush/BlueNoise.hpp
    Fill/Fill3DHoneycomb.cpp
    Fill/Fill3DHoneycomb.hpp
    Fill/FillAdaptive.cpp
    Fill/FillAdaptive.hpp
    Fill/FillBase.cpp
    Fill/FillBase.hpp
    Fill/FillConcentric.cpp
    Fill/FillConcentric.hpp
    Fill/FillSpiralInset.cpp
    Fill/FillSpiralInset.hpp
    Fill/FillWave.cpp
    Fill/FillWave.hpp
    Fill/FillConcentricInternal.cpp
    Fill/FillConcentricInternal.hpp
    Fill/FillCornerSmoothing.cpp
    Fill/FillCornerSmoothing.hpp
    FDMHollowing.cpp
    FDMHollowing.hpp
    Fill/Fill.cpp
    Fill/FillCrossHatch.cpp
    Fill/FillCrossHatch.hpp
    Fill/FillGyroid.cpp
    Fill/FillGyroid.hpp
    Fill/FillHoneycomb.cpp
    Fill/FillHoneycomb.hpp
    Fill/Fill.hpp
    Fill/FillLightning.cpp
    Fill/FillLightning.hpp
    Fill/FillLine.cpp
    Fill/FillLine.hpp
    Fill/FillPlanePath.cpp
    Fill/FillPlanePath.hpp
    Fill/FillRectilinear.cpp
    Fill/FillRectilinear.hpp
    Fill/AdaptiveInfillField.cpp
    Fill/AdaptiveInfillField.hpp
    Fill/UnderTopInfill.hpp
    Fill/FillTpmsD.cpp
    Fill/FillTpmsD.hpp
    Fill/FillTpmsFK.cpp
    Fill/FillTpmsFK.hpp
    Fill/Lightning/DistanceField.cpp
    Fill/Lightning/DistanceField.hpp
    Fill/Lightning/Generator.cpp
    Fill/Lightning/Generator.hpp
    Fill/Lightning/Layer.cpp
    Fill/Lightning/Layer.hpp
    Fill/Lightning/TreeNode.cpp
    Fill/Lightning/TreeNode.hpp
    Flow.cpp
    Flow.hpp
    FlushVolCalc.cpp
    FlushVolCalc.hpp
    Format/3mf.cpp
    Format/3mf.hpp
    Format/AMF.cpp
    Format/AMF.hpp
    Format/AssembleList.cpp
    Format/AssembleList.hpp
    Format/bbs_3mf.cpp
    Format/bbs_3mf.hpp
    Format/LazyFaceStrings.hpp
    Format/SharedProjectCopy.cpp
    Format/SharedProjectCopy.hpp
    Format/BambuExport.cpp
    Format/BambuExport.hpp
    Format/BambuKeyAliases.cpp
    Format/BambuKeyAliases.hpp
    Format/BambuMultiDiameter.cpp
    Format/BambuMultiDiameter.hpp
    Format/BambuKnownKeys.cpp
    Format/BambuUiKeys.cpp
    Format/BambuUiKeys.hpp
    Format/DRC.cpp
    Format/DRC.hpp
    Format/GLTF.cpp
    Format/GLTF.hpp
    Format/ResourcePathUtils.hpp
    format.hpp
    Format/DXF.cpp
    Format/DXF.hpp
    Format/OBJ.cpp
    Format/OBJ.hpp
    Format/objparser.cpp
    Format/objparser.hpp
    Format/SL1.cpp
    Format/SL1.hpp
    Format/STEP.cpp
    Format/STEP.hpp
    Format/STEPExport.cpp
    Format/STEPExport.hpp
    BRep/MeshToBRep.cpp
    BRep/MeshToBRep.hpp
    BRep/CadBody.cpp
    BRep/CadBody.hpp
    BRep/CadEdit.cpp
    BRep/CadEdit.hpp
    BRep/CadShape.hpp
    Format/STL.cpp
    Format/STL.hpp
    Format/svg.cpp
    Format/svg.hpp
    Format/ZipperArchiveImport.cpp
    Format/ZipperArchiveImport.hpp
    GCode/AdaptivePAInterpolator.cpp
    GCode/AdaptivePAInterpolator.hpp
    GCode/AdaptivePAProcessor.cpp
    GCode/AdaptivePAProcessor.hpp
    GCode/AvoidCrossingPerimeters.cpp
    GCode/AvoidCrossingPerimeters.hpp
    GCode/ConflictChecker.cpp
    GCode/ConflictChecker.hpp
    GCode/ExtruderReachCheck.cpp
    GCode/ExtruderReachCheck.hpp
    GCode/HeadCollisionCheck.cpp
    GCode/HeadCollisionCheck.hpp
    GCode/CoolingBuffer.cpp
    GCode/CoolingBuffer.hpp
    GCode.cpp
    GCode/ExtrusionProcessor.hpp
    GCode/FanMover.cpp
    GCode/FanMover.hpp
    GCode/ObjectBlockFans.hpp
    GCode/OverhangRamp.cpp
    GCode/OverhangRamp.hpp
    GCode/LayerTimeSpeedSmoothingFilter.cpp
    GCode/LayerTimeSpeedSmoothingFilter.hpp
    GCode/LayerTimeSpread.cpp
    GCode/LayerTimeSpread.hpp
    GCode/MinLayerTimePause.cpp
    GCode/MinLayerTimePause.hpp
    GCode/MixedLayeringTower.cpp
    GCode/MixedLayeringTower.hpp
    GCode/GCodeProcessor.cpp
    GCode/GCodeProcessor.hpp
    GCode/ElegooGCodeProcessorHelper.cpp
    GCode/MultiAcePurge.cpp
    GCode/MultiAcePurge.hpp
    GCode/ObjectFilamentOverrides.cpp
    GCode/ObjectFilamentOverrides.hpp
    GCode/PreCoolingInjector.cpp
    GCode/PreCoolingInjector.hpp
    SliceCompare/Snapshot.cpp
    SliceCompare/Snapshot.hpp
    SliceCompare/Diff.cpp
    SliceCompare/Diff.hpp
    GCode.hpp
    GCode/PchipInterpolatorHelper.cpp
    GCode/PchipInterpolatorHelper.hpp
    GCode/PostProcessor.cpp
    GCode/PostProcessor.hpp
    GCode/PressureEqualizer.cpp
    GCode/PressureEqualizer.hpp
    GCode/PrintExtents.cpp
    GCode/PrintExtents.hpp
    GCodeReader.cpp
    GCodeTemplateLint.cpp
    GCodeTemplateLint.hpp
    GCodeReader.hpp
    GCode/RetractWhenCrossingPerimeters.cpp
    GCode/RetractWhenCrossingPerimeters.hpp
    GCode/TimelapsePosPicker.cpp
    GCode/TimelapsePosPicker.hpp
    GCode/PreciseSeam.cpp
    GCode/PreciseSeam.hpp
    GCode/SeamPlacer.cpp
    GCode/SeamPlacer.hpp
    GCode/SeamAutoPaint.cpp
    GCode/SeamAutoPaint.hpp
    #GCodeSender.cpp
    #GCodeSender.hpp
    GCode/SmallAreaInfillFlowCompensator.cpp
    GCode/SmallAreaInfillFlowCompensator.hpp
    GCode/SmallAreaInfillFlowCompensationModel.cpp
    GCode/SmallAreaInfillFlowCompensationModel.hpp
    GCode/SpiralVase.cpp
    GCode/SpiralVase.hpp
    GCode/WipePathHelpers.cpp
    GCode/WipePathHelpers.hpp
    GCode/ThumbnailData.cpp
    GCode/ThumbnailData.hpp
    GCode/BedLevelingTool.cpp
    GCode/BedLevelingTool.hpp
    GCode/RequiredPlaceholders.cpp
    GCode/RequiredPlaceholders.hpp
    GCode/StartupSound.cpp
    GCode/StartupSound.hpp
    GCode/SupportFilament.cpp
    GCode/SupportFilament.hpp
    GCode/Thumbnails.cpp
    GCode/Thumbnails.hpp
    GCode/ToolOrdering.cpp
    GCode/ToolOrdering.hpp
    GCode/ToolOrderUtils.cpp
    GCode/ToolOrderUtils.hpp
    GCode/WipeTower2.cpp
    GCode/WipeTower2.hpp
    GCode/WipeTowerBands.hpp
    GCode/WipeTower.cpp
    GCode/WipeTower.hpp
    GCode/WipeTowerEstimate.cpp
    GCode/WipeTowerEstimate.hpp
    GCode/WipeTowerInterface.cpp
    GCode/WipeTowerInterface.hpp
    GCodeWriter.cpp
    GCodeWriter.hpp
    Geometry/Bicubic.hpp
    Geometry/ArcWelder.hpp
    Geometry/Circle.cpp
    Geometry/Circle.hpp
    Geometry/ConvexHull.cpp
    Geometry/ConvexHull.hpp
    Geometry.cpp
    Geometry/Curves.hpp
    Geometry.hpp
    Geometry/MedialAxis.cpp
    Geometry/MedialAxis.hpp
    Geometry/Voronoi.cpp
    Geometry/Voronoi.hpp
    Geometry/VoronoiInt.hpp
    Geometry/VoronoiOffset.cpp
    Geometry/VoronoiOffset.hpp
    Geometry/VoronoiUtilsCgal.cpp
    Geometry/VoronoiUtilsCgal.hpp
    Geometry/VoronoiUtils.cpp
    Geometry/VoronoiUtils.hpp
    Geometry/VoronoiVisualUtils.hpp
    Int128.hpp
    InstanceLock.cpp
    InstanceLock.hpp
    KDTreeIndirect.hpp
    Layer.cpp
    Layer.hpp
    LayerRegion.cpp
    AutoDrop.cpp
    AutoDrop.hpp
    LayOnFace.cpp
    LayOnFace.hpp
    libslic3r.cpp
    libslic3r.h
    LifecycleEvents.hpp
    LifecycleFire.hpp
    Line.cpp
    Line.hpp
    LocalesUtils.cpp
    LocalesUtils.hpp
    MarchingSquares.hpp
    Measure.cpp
    Measure.hpp
    MeasureUtils.hpp
    MeshEdit.cpp
    MeshEdit.hpp
    MeshSculpt.cpp
    MeshSculpt.hpp
    MeshRemesh.cpp
    MeshRemesh.hpp
    MeshRound.cpp
    MeshRound.hpp
    QuadRemesh.cpp
    QuadRemesh.hpp
    MeshSplitImpl.hpp
    MinAreaBoundingBox.cpp
    MinAreaBoundingBox.hpp
    MinimumSpanningTree.cpp
    MinimumSpanningTree.hpp
    MixedFilament.cpp
    MixedFilament.hpp
    MixedFilamentCliGates.cpp
    MixedFilamentCliGates.hpp
    MixedSublayer.cpp
    MixedSublayer.hpp
    CliNamedPresets.cpp
    CliNamedPresets.hpp
    CliPresetSlots.cpp
    CliPresetSlots.hpp
    CliAmfInch.hpp
    CliOutput.cpp
    CliOutput.hpp
    BambuExtruderMap.cpp
    BambuExtruderMap.hpp
    AdaptiveFlowTable.cpp
    AdaptiveFlowTable.hpp
    FirstLayerTest.cpp
    FirstLayerTest.hpp
    MaxFlowTest.cpp
    MaxFlowTest.hpp
    BambuFlowSupport.cpp
    BambuFlowSupport.hpp
    BambuDualNozzleSync.cpp
    BambuDualNozzleSync.hpp
    PlatePrintHistory.cpp
    PlatePrintHistory.hpp
    BambuNozzleMappingRequest.cpp
    BambuNozzleMappingRequest.hpp
    MultiNozzleUtils.cpp
    MultiNozzleUtils.hpp
    FilamentMapDecision.cpp
    FilamentMapDecision.hpp
    FilamentMapDecisionCache.hpp
    FilamentGroup.cpp
    FilamentGroup.hpp
    FilamentGroupUtils.cpp
    FilamentGroupUtils.hpp
    FlushVolPredictor.cpp
    FlushVolPredictor.hpp
    FlushVolumeOverrides.cpp
    FlushVolumeOverrides.hpp
    filament_mixer.cpp
    filament_mixer.h
    filament_mixer_model.h
    miniz_extension.cpp
    miniz_extension.hpp
    ModelArrange.cpp
    ModelArrange.hpp
    Model.cpp
    Model.hpp
    PartMeshReplace.cpp
    PartMeshReplace.hpp
    MTUtils.hpp
    MultiMaterialSegmentation.cpp
    MultiMaterialSegmentation.hpp
    MultiPoint.cpp
    MultiPoint.hpp
    MutablePolygon.cpp
    MutablePolygon.hpp
    MutablePriorityQueue.hpp
    NormalUtils.cpp
    NormalUtils.hpp
    NozzleSync.cpp
    NozzleSync.hpp
    FilamentSyncMatch.cpp
    FilamentSyncMatch.hpp
    PlateBedTypes.cpp
    PlateBedTypes.hpp
    PrimeTowerDefaults.cpp
    PrimeTowerDefaults.hpp
    FineDetail.cpp
    FineDetail.hpp
    NoTopLayers.cpp
    NoTopLayers.hpp
    PaintedInset.cpp
    PaintedInset.hpp
    PaintedInsetColour.cpp
    PaintedInsetColour.hpp
    PaintedInsetGhost.cpp
    PaintedInsetGhost.hpp
    PaintedInsetPermanent.cpp
    PaintedInsetPermanent.hpp
    PaintedInsetPockets.hpp
    PaintedInsetSweep.cpp
    PaintedInsetSweep.hpp
    LayerCuts.hpp
    ResinWells.cpp
    ResinWells.hpp
    ThinFeatures.cpp
    ThinFeatures.hpp
    NSVGUtils.cpp
    NSVGUtils.hpp
    SvgSplit.cpp
    SvgSplit.hpp
    ObjColorMatch.cpp
    ObjColorMatch.hpp
    ObjColorUtils.hpp
    ObjectID.cpp
    ObjectID.hpp
    Optimize/BruteforceOptimizer.hpp
    Optimize/NLoptOptimizer.hpp
    Optimize/Optimizer.hpp
    Orient.cpp
    Orient.hpp
    ParallelForFirstError.hpp
    ParameterUtils.cpp
    ParameterUtils.hpp
    pchheader.cpp
    pchheader.hpp
    PerimeterGenerator.cpp
    PerimeterGenerator.hpp
    PlaceholderParser.cpp
    PlaceholderParser.hpp
    Platform.cpp
    Platform.hpp
    PNGReadWrite.cpp
    PNGReadWrite.hpp
    Point.cpp
    Point.hpp
    Polygon.cpp
    Polygon.hpp
    PolygonTrimmer.cpp
    PolygonTrimmer.hpp
    Polyline.cpp
    Polyline.hpp
    PresetBundle.cpp
    PresetBundle.hpp
    PresetGcodeSync.cpp
    PresetGcodeSync.hpp
    StartupProfile.cpp
    StartupProfile.hpp
    Preset.cpp
    Preset.hpp
    CustomView.cpp
    CustomView.hpp
    CustomViewEdit.cpp
    CustomViewEdit.hpp
    SettingsFolds.cpp
    SettingsFolds.hpp
    SettingsView.cpp
    SettingsView.hpp
    PresetFlowVariant.cpp
    PresetFlowVariant.hpp
    PrincipalComponents2D.cpp
    PrincipalComponents2D.hpp
    PrinterModelSpecs.cpp
    PrinterModelSpecs.hpp
    FilamentPresetExport.cpp
    FilamentPresetExport.hpp
    ProcessPresetExport.cpp
    ProcessPresetExport.hpp
    PresetManagerModel.cpp
    PresetManagerModel.hpp
    PrintApply.cpp
    PrintMode.cpp
    PrintMode.hpp
    PrintBase.cpp
    InfillVibration.cpp
    InfillVibration.hpp
    MemoryGuardPolicy.hpp
    MemoryMode.cpp
    MemoryMode.hpp
    PrintBase.hpp
    WarningText.hpp
    SlicingStatusCollector.hpp
    PrintConfig.cpp
    PrintConfig.hpp
    NozzleOverride.cpp
    NozzleOverride.hpp
    NozzleProcess.cpp
    NozzleProcess.hpp
    NozzleRackMemory.cpp
    NozzleRackMemory.hpp
    ProjectSwapGuard.hpp
    NozzleStripModel.cpp
    NozzleStripModel.hpp
    PrinterSectionLayout.hpp
    SidebarLayout.hpp
    SidebarSections.cpp
    SidebarSections.hpp
    ToolSlots.cpp
    ToolSlots.hpp
    ConsistentLayerTime.cpp
    ConsistentLayerTime.hpp
    LightWallProtection.cpp
    LightWallProtection.hpp
    PrimeIntoModel.cpp
    PrimeIntoModel.hpp
    ConsistentLayerTimeInfill.cpp
    ConsistentLayerTimeInfill.hpp
    LayerTimeSpeedSmoothing.cpp
    LayerTimeSpeedSmoothing.hpp
    Print.cpp
    Print.hpp
    PrintObject.cpp
    PrintObjectSlice.cpp
    PrintRegion.cpp
    ProjectSchemaVersion.cpp
    ProjectSchemaVersion.hpp
    ProjectTask.cpp
    ProjectTask.hpp
    QuadricEdgeCollapse.cpp
    QuadricEdgeCollapse.hpp
    ScaleToVolume.hpp
    Semver.cpp
    Shape/TextShape.cpp
    Shape/TextShape.hpp
    ShortEdgeCollapse.cpp
    ShortEdgeCollapse.hpp
    ShortestPath.cpp
    ShortestPath.hpp
    SLA/AGGRaster.hpp
    SLA/BoostAdapter.hpp
    SLA/Clustering.cpp
    SLA/Clustering.hpp
    SLA/ConcaveHull.cpp
    SLA/ConcaveHull.hpp
    SLA/Concurrency.hpp
    SLA/Hollowing.cpp
    SLA/Hollowing.hpp
    SLA/IndexedMesh.cpp
    SLA/IndexedMesh.hpp
    SLA/JobController.hpp
    SLA/Pad.cpp
    SLA/Pad.hpp
    SLAPrint.cpp
    SLAPrint.hpp
    SLAPrintSteps.cpp
    SLAPrintSteps.hpp
    SLA/RasterBase.cpp
    SLA/RasterBase.hpp
    SLA/RasterToPolygons.cpp
    SLA/RasterToPolygons.hpp
    SLA/ReprojectPointsOnMesh.hpp
    SLA/Rotfinder.cpp
    SLA/Rotfinder.hpp
    SLA/SpatIndex.cpp
    SLA/SpatIndex.hpp
    SLA/SupportPointGenerator.cpp
    SLA/SupportPointGenerator.hpp
    SLA/SupportPoint.hpp
    SLA/SupportTreeBuilder.cpp
    SLA/SupportTreeBuilder.hpp
    SLA/SupportTreeBuildsteps.cpp
    SLA/SupportTreeBuildsteps.hpp
    SLA/SupportTree.cpp
    SLA/SupportTree.hpp
    #SLA/SupportTreeIGL.cpp
    SLA/SupportTreeMesher.cpp
    SLA/SupportTreeMesher.hpp
    SliceBake.cpp
    SliceBake.hpp
    SlicesToTriangleMesh.cpp
    SlicesToTriangleMesh.hpp
    SlicingAdaptive.cpp
    SlicingAdaptive.hpp
    AdaptiveLayerMerge.cpp
    AdaptiveLayerMerge.hpp
    Slicing.cpp
    Slicing.hpp
    Support/SupportCommon.cpp
    Support/SupportCommon.hpp
    Support/SupportInterlock.cpp
    Support/SupportInterlock.hpp
    Support/SupportInterfaceRules.hpp
    Support/SupportLayer.hpp
    Support/SupportMaterial.cpp
    Support/SupportMaterial.hpp
    Support/SupportGridInternal.hpp
    Support/SupportMergePlan.cpp
    Support/SupportMergePlan.hpp
    Support/SupportOverhangDetect.cpp
    Support/SupportOverhangDetect.hpp
    Support/SupportOverlapCheck.cpp
    Support/SupportOverlapCheck.hpp
    Support/SupportOverhangHighlight.cpp
    Support/SupportOverhangHighlight.hpp
    Support/SupportParameters.hpp
    Support/Stabilizers.cpp
    Support/Stabilizers.hpp
    Support/SupportLayerAt.cpp
    Support/SupportLayerAt.hpp
    Support/SupportAnchors.cpp
    Support/SupportAnchors.hpp
    Support/BrimFins.cpp
    Support/BrimFins.hpp
    Support/Fins.cpp
    Support/Fins.hpp
    Support/FinWalls.cpp
    Support/FinWalls.hpp
    Support/FinBake.cpp
    Support/FinBake.hpp
    Support/FinMesh.cpp
    Support/FinMesh.hpp
    Support/StabilizerMesh.cpp
    Support/StabilizerMesh.hpp
    Support/StabilizerBake.cpp
    Support/StabilizerBake.hpp
    Support/SupportSpotsGenerator.cpp
    Support/SupportSpotsGenerator.hpp
    Support/TreeModelVolumes.cpp
    Support/TreeModelVolumes.hpp
    Support/TreeSupport3D.cpp
    Support/TreeSupport3D.hpp
    Support/TreeSupportCommon.hpp
    Support/TreeSupport.cpp
    Support/TreeSupport.hpp
    SupportActivity.hpp
    SupportSet.cpp
    SupportSet.hpp
    SurfaceCollection.cpp
    SurfaceCollection.hpp
    Surface.cpp
    Surface.hpp
    SurfaceMesh.hpp
    SVG.cpp
    SVG.hpp
    Technologies.hpp
    Tesselate.cpp
    Tesselate.hpp
    TextConfiguration.hpp
    TextureDisplacement.cpp
    TextureDisplacement.hpp
    TextureDisplacementGuards.cpp
    TextureDisplacementGuards.hpp
    # Texture-to-Multicolor: the types only (Model::texture_mesh). The sources are added below
    # when SLIC3R_TEXTURE_IMPORT is on.
    TexturePainting.hpp
    TextureBake/TextureBakeIndex.cpp
    TextureBake/TextureBakeIndex.hpp
    TextureBake/TextureBakeSubdivide.cpp
    TextureBake/TextureBakeSubdivide.hpp
    TextureBake/TextureBakeRegularize.cpp
    TextureBake/TextureBakeRegularize.hpp
    TextureBake/TextureBakeRelocate.cpp
    TextureBake/TextureBakeRelocate.hpp
    TextureBake/TextureBakeFlip.cpp
    TextureBake/TextureBakeFlip.hpp
    TextureBake/TextureBakeDebug.cpp
    TextureBake/TextureBakeDebug.hpp
    TextureBake/TextureBakeDisplace.cpp
    TextureBake/TextureBakeDisplace.hpp
    TextureBake/TextureBakeDecimate.cpp
    TextureBake/TextureBakeDecimate.hpp
    TextureBake/TextureBakeRepair.cpp
    TextureBake/TextureBakeRepair.hpp
    TextureBake/TextureBakePipeline.cpp
    TextureBake/TextureBakePipeline.hpp
    TextureBake/TextureBakeMesh.cpp
    TextureBake/TextureBakeMesh.hpp
    Thread.cpp
    Thread.hpp
    Time.cpp
    Time.hpp
    Timer.cpp
    Timer.hpp
    TriangleMesh.cpp
    TriangleMesh.hpp
    TriangleMeshSlicer.cpp
    TriangleMeshSlicer.hpp
    TriangleSelector.cpp
    TriangleSelector.hpp
    SpreadPaint.cpp
    SpreadPaint.hpp
    TriangleSetSampling.cpp
    TriangleSetSampling.hpp
    TriangulateWall.cpp
    TriangulateWall.hpp
    utils.cpp
    Utils.hpp
    UntrustedInput.cpp
    UntrustedInput.hpp
    ModelBrowserRules.cpp
    ModelBrowserRules.hpp
    Layerling.cpp
    Layerling.hpp
    VariableWidth.cpp
    VariableWidth.hpp
    Zipper.cpp
    Zipper.hpp
    ZipWorkDir.cpp
    ZipWorkDir.hpp
    ZipOpen.cpp
    ZipOpen.hpp
    ZipWorkCleaner.cpp
    ZipWorkCleaner.hpp
    CoalescingWorker.cpp
    CoalescingWorker.hpp
    SurfaceCollision.cpp
    SurfaceCollision.hpp
)

if (APPLE)
    list(APPEND lisbslic3r_sources
            MacUtils.mm
            Format/ModelIO.hpp
            Format/ModelIO.mm
        )
endif ()

# Texture-to-Multicolor (SLIC3R_TEXTURE_IMPORT, set at the top level from find_package(assimp)).
if (SLIC3R_TEXTURE_IMPORT)
    list(APPEND lisbslic3r_sources
            Format/AssimpImport.cpp
            Format/AssimpImport.hpp
            TexturePainting.cpp
            # TextureToColor/*.cpp live in libslic3r_cgal (CGAL + Eigen solvers need non-MPL2 Eigen;
            # libslic3r gets EIGEN_MPL2_ONLY via QuadriFlow). Headers stay here for the include path.
            TextureToColor/TextureToColor.hpp
            TextureToColor/ColorUtils.hpp
        )
endif ()

add_library(libslic3r STATIC ${lisbslic3r_sources} 
    ${OpenVDBUtils_SOURCES})
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${lisbslic3r_sources})
# -DSLIC3R_UNITY_BUILD=ON: these sources do not survive being merged with their batch neighbours
# (duplicate file-local names or leaking macros), so they keep their own translation unit.
slic3r_unity_build(libslic3r SKIP
    AgentTestMode.cpp               # tests/automation links it alone; a batch would pull its neighbours' dependencies
    ClipperUtils.cpp                # includes clipper2/clipper.h; must not share a TU with ClipperZUtils.cpp
    ClipperZUtils.cpp               # clipper2_z.hpp must precede clipper.h (MSVC C1189 in unity batches)
    Config.cpp                      # CEREAL_REGISTER_TYPE binds to every archive included before it
    Model.cpp                       # CEREAL_REGISTER_TYPE binds to every archive included before it
    ObjectID.cpp                    # CEREAL_REGISTER_TYPE binds to every archive included before it
    PrintConfig.cpp                 # CEREAL_REGISTER_TYPE binds to every archive included before it
    GCode/WipeTower.cpp             # file-local constants also defined in WipeTower2.cpp
    GCode/WipeTowerInterface.cpp    # anonymous-namespace option_of() also in WipeTowerEstimate.cpp
    MixedFilament.cpp               # its struct RGB clashes with Slic3r::RGB from Color.hpp
    SLA/Rotfinder.cpp               # DOWN becomes ambiguous
    SLA/SupportTree.cpp             # libnest2d nlopt optimizer headers clash with Optimize/NLoptOptimizer.hpp
    SLA/SupportTreeMesher.cpp       # sphere()/Portion clash with a neighbour
    Support/SupportMaterial.cpp     # support_types_interface also defined in SupportCommon.cpp
    Support/SupportOverhangDetect.cpp # new (support highlight phase 4): defines SUPPORT_SURFACES_OFFSET_PARAMETERS; kept apart so the batches stay as they were
    utils.cpp                       # needs <windows.h> without a neighbour's lean/extra macros
    InstanceLock.cpp                # boost::interprocess file_lock pulls in <windows.h>; keep out of unity batches
    Format/bbs_3mf.cpp              # file-local tag/version constants also defined in Format/3mf.cpp
    Emboss.cpp                      # defines STB_TRUETYPE_IMPLEMENTATION before its include
    FontFallback.cpp                # includes imstb_truetype.h without the implementation, keep away from Emboss.cpp
    InlineShapes.cpp                # file-local helpers (fnv1a64, append_utf8, fail) with common names
    CodeEmboss.cpp                  # file-local rectangle()/circle()/to_svg() helpers with common names
    ImageTrace.cpp                  # using namespace image_trace_detail (to_svg(), luminance() ...)
    Format/GLTF.cpp                 # defines CGLTF_IMPLEMENTATION before its include
    Format/AssimpImport.cpp         # Assimp headers + heavy FBX/glTF path; keep out of unity batches
    TexturePainting.cpp             # OpenCV + TextureToColor bridge; large TU
    FilamentGroup.cpp               # namespace-scope using namespace FilamentGroupUtils - FilamentInfo ambiguity
    Format/ZipperArchiveImport.cpp  # read_ini()/CONFIG_FNAME also in Format/SL1.cpp
    Arrange.cpp                     # namespace-scope using namespace libnest2d
    CutUtils.cpp                    # namespace-scope using namespace Geometry
    Fill/FillTpmsFK.cpp             # file-scope using namespace std
    Format/svg.cpp                  # had a file-scope using namespace ClipperLib; kept apart so the batches stay as they were
    QuadricEdgeCollapse.cpp         # namespace-scope using namespace QuadricEdgeCollapse
    Arachne/utils/SquareGrid.cpp    # namespace-scope using namespace Slic3r::Arachne
    SLA/ConcaveHull.cpp             # its to_vec2() differs only by return type from SupportTreeBuildsteps.hpp's
    MinAreaBoundingBox.cpp          # libnest2d headers (opt namespace, boost.geometry traits for Point) clash with neighbours
    SLAPrint.cpp                    # libnest2d headers clash with neighbours
    ZipOpen.cpp                     # file-local ascii_lower()/utf8_path() also in ZipWorkDir.cpp
    ZipWorkDir.cpp                  # file-local ascii_lower()/utf8_path()/leaf_exists() with common names
    ZipWorkCleaner.cpp              # file-local path_utf8()/utf8_path() and <windows.h>
    SLA/Pad.cpp                     # libnest2d headers clash with neighbours
    Support/TreeSupport.cpp         # libnest2d headers clash with neighbours
    Format/STEP.cpp                 # OCCT's Handle() macro breaks CGAL headers in neighbours
    Format/STEPExport.cpp           # OCCT's Handle() macro breaks CGAL headers in neighbours
    BRep/MeshToBRep.cpp             # OCCT's Handle() macro breaks CGAL headers in neighbours
    BRep/CadEdit.cpp                # OCCT's Handle() macro breaks CGAL headers in neighbours
    Shape/TextShape.cpp             # OCCT's Handle() macro breaks CGAL headers in neighbours
    Geometry/VoronoiUtilsCgal.cpp   # CGAL must come before OCCT's Handle() macro (Model.hpp -> STEP.hpp)
    FlushVolCalc.cpp                # calls RGB2HSV() from libslic3r_gui; alone it is dropped by the linker in libslic3r_tests
    Showcase/ShowcaseVideo.cpp      # file-local vector helpers (V3, v_add, PI) with common names
    Showcase/ShowcaseEncoder.cpp    # boost::process pulls in <windows.h>; png.h setjmp
    PaintSplitWorkerClient.cpp      # boost::process and <windows.h> (the Job Object)
    Showcase/ShowcasePath.cpp       # file-local helpers (lower, edit_distance, pv_*) with common names
    Showcase/ShowcaseRenderCli.cpp  # file-local helpers (cli_lower, parse_number) with common names
    Showcase/ShowcaseHdr.cpp        # file-local hdr_* helpers and a TBB include; kept out of the unity batches
    Showcase/ShowcaseHdriLibrary.cpp # file-local hdri_stem; OpenSSL through ImageFill
    Layerling.cpp                   # file-local helpers (lower, trim, starts_with) with common names
    PaintedInsetColour.cpp          # file-local helpers with common names, as in the other PaintedInset files
    PaintedInsetPermanent.cpp       # file-local UnionFind, NOISE and joined() also in PaintedInset.cpp
)

if (SLIC3R_STATIC)
    set(CGAL_Boost_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
endif ()
set(CGAL_DO_NOT_WARN_ABOUT_CMAKE_BUILD_TYPE ON CACHE BOOL "" FORCE)

cmake_policy(PUSH)
cmake_policy(SET CMP0011 NEW)
find_package(CGAL REQUIRED)
find_package(OpenCV REQUIRED core)
cmake_policy(POP)

set(_libslic3r_cgal_sources
    CutSurface.hpp CutSurface.cpp
    IntersectionPoints.hpp IntersectionPoints.cpp
    MeshBoolean.hpp MeshBoolean.cpp
    TryCatchSignal.hpp TryCatchSignal.cpp
    Triangulation.hpp Triangulation.cpp
)
# SM Texture-to-Multicolor CGAL sources. TextureImportMeshRepair is named so to avoid clashing
# with Edge's OpenVDB MeshRepair.hpp (voxel remesh / round). TextureToColor clustering / remesh /
# SDF pull CGAL Eigen_solver_traits (SimplicialCholesky), so they must not compile under
# libslic3r's EIGEN_MPL2_ONLY (from QuadriFlow).
set(_texture_cgal_sources
    TextureImportMeshRepair.hpp TextureImportMeshRepair.cpp
    TextureToColor/TextureToColor.cpp
    TextureToColor/ColorUtils.cpp
)
if (SLIC3R_TEXTURE_IMPORT)
    list(APPEND _libslic3r_cgal_sources ${_texture_cgal_sources})
endif ()
add_library(libslic3r_cgal STATIC ${_libslic3r_cgal_sources})
target_include_directories(libslic3r_cgal PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
if (SLIC3R_TEXTURE_IMPORT)
    # TextureToColor/*.cpp need both TextureToColor/ (Callbacks.hpp, TriMesh.hpp) and the
    # libslic3r root (Point.hpp via TriMesh.hpp's #include "Point.hpp"). Global -Isrc covers
    # "libslic3r/Point.hpp", not the bare "Point.hpp" used inside TextureToColor headers.
    target_include_directories(libslic3r_cgal PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/TextureToColor
    )
    # No CGAL_LINKED_WITH_TBB, not even on these sources: they call tbb:: directly and use no
    # CGAL concurrency tag. The define also switches CGAL::Kd_tree (the AABB_tree distance
    # accelerator) to TBB containers, so setting it on some translation units and not on
    # others gives two layouts of the same template (an ODR violation that crashed
    # AABB_tree::closest_point in the colour-boundary smoothing). Same CGAL flags as main.
endif ()

# Reset compile options of libslic3r_cgal. Despite it being linked privately, CGAL options
# (-frounding-math) still propagate to dependent libs which is not desired.
get_target_property(_cgal_tgt CGAL::CGAL ALIASED_TARGET)
if (NOT TARGET ${_cgal_tgt})
    set (_cgal_tgt CGAL::CGAL)
endif ()
get_target_property(_opts ${_cgal_tgt} INTERFACE_COMPILE_OPTIONS)
if (_opts)
    set(_opts_bad "${_opts}")
    set(_opts_good "${_opts}")
    list(FILTER _opts_bad INCLUDE REGEX frounding-math)
    list(FILTER _opts_good EXCLUDE REGEX frounding-math)
    set_target_properties(${_cgal_tgt} PROPERTIES INTERFACE_COMPILE_OPTIONS "${_opts_good}")
    target_compile_options(libslic3r_cgal PRIVATE "${_opts_bad}")
endif()

target_link_libraries(libslic3r_cgal PRIVATE ${_cgal_tgt} eigen admesh libigl mcut boost_libs)
if (SLIC3R_TEXTURE_IMPORT)
    if (WIN32)
        target_compile_definitions(libslic3r_cgal PRIVATE NOMINMAX)
    endif ()
    # TBB: the texture sources' parallel loops. opencv_world: TextureToColor.cpp samples cv::Mat
    # textures (same as libslic3r).
    target_link_libraries(libslic3r_cgal PRIVATE TBB::tbb opencv_world)
endif ()

if (MSVC AND "${CMAKE_SIZEOF_VOID_P}" STREQUAL "4") # 32 bit MSVC workaround
    target_compile_definitions(libslic3r_cgal PRIVATE CGAL_DO_NOT_USE_MPZF)
endif ()

encoding_check(libslic3r)

target_compile_definitions(libslic3r PUBLIC -DUSE_TBB -DTBB_USE_CAPTURED_EXCEPTION=0)
# Python plugins: the lifecycle-event fire sites in Print / GCode / Preset (LifecycleFire.hpp)
# compile only with the flag. PRIVATE, so libslic3r's consumers are unchanged; libslic3r_gui
# sets it PUBLIC for the GUI fire sites. OFF builds never see the definition.
if (EDGE_PYTHON_PLUGINS)
    target_compile_definitions(libslic3r PRIVATE EDGE_PYTHON_PLUGINS)
endif ()
# Make source directory PUBLIC so other modules (like libslic3r_gui) can include headers like SentryWrapper.hpp
target_include_directories(libslic3r PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
if (SLIC3R_TEXTURE_IMPORT)
    # TextureToColor/ is PUBLIC so GUI can include TextureToColor.hpp via the short include path SM uses.
    target_include_directories(libslic3r PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/TextureToColor)
endif ()
target_include_directories(libslic3r SYSTEM PUBLIC ${EXPAT_INCLUDE_DIRS})
if (WIN32)
    # Orca #17290: expat is linked statically; upstream headers declare the API __declspec(dllimport)
    # unless XML_STATIC is defined. Edge (Snapmaker #590): the pinned copy is built with 64-bit
    # position counters (EXPAT_LARGE_SIZE), and the header has to agree with it.
    target_compile_definitions(libslic3r PUBLIC XML_STATIC XML_LARGE_SIZE)
endif()

# Find the OCCT and related libraries
set(OpenCASCADE_DIR "${OCCT_PREFIX}/lib/cmake/occt")
find_package(OpenCASCADE REQUIRED)
target_include_directories(libslic3r SYSTEM PUBLIC ${OpenCASCADE_INCLUDE_DIR})

find_package(JPEG REQUIRED)

set(OCCT_LIBS
    TKXDESTEP
    TKSTEP
    TKSTEP209
    TKSTEPAttr
    TKSTEPBase
    TKXCAF
    TKXSBase
    TKVCAF
    TKCAF
    TKLCAF
    TKCDF
    TKV3d
    TKService
    TKMesh
    # ModelingAlgorithms (deps/OCCT/OCCT.cmake): B-rep fillet/chamfer, offset/shell, features.
    TKFeat
    TKOffset
    TKFillet
    TKBool
    TKBO
    TKPrim
    TKHLR
    TKShHealing
    TKTopAlgo
    TKGeomAlgo
    TKBRep
    TKGeomBase
    TKG3d
    TKG2d
    TKMath
    TKernel
)

find_package(libnoise REQUIRED)
target_link_libraries(libslic3r
    PUBLIC
        admesh
        # PUBLIC so libslic3r_gui and the libslic3r tests both see ColorSolver.hpp;
        # the batch colour-match dialog is its only caller today.
        colorsolver
        libigl
        libnest2d
        miniz
        opencv_world
    PRIVATE
        ${CMAKE_DL_LIBS}
        ${EXPAT_LIBRARIES}
        ${OCCT_LIBS}
        boost_libs
        cereal::cereal
        cgltf
        Clipper2
        eigen
        glu-libtess
        JPEG::JPEG
        libslic3r_cgal
        manifold::manifold
        draco::draco
        mcut
        meshoptimizer
        noise::noise
        PNG::PNG
        qhull
        qoi
        semver
        TBB::tbb
        TBB::tbbmalloc
        ZLIB::ZLIB
    )

if (WIN32)
    target_link_libraries(libslic3r PRIVATE OpenSSL::Crypto crypt32 ws2_32)
else()
    # Link freetype for OCCT dependency (CAD operations need font rendering)
    target_link_libraries(libslic3r PRIVATE ${FREETYPE_LIBRARIES})
    target_link_libraries(libslic3r PRIVATE OpenSSL::Crypto)
    if (NOT APPLE)
        target_link_libraries(libslic3r PRIVATE fontconfig)
    endif()
endif()

if (APPLE)
    find_library(FOUNDATION Foundation REQUIRED)
    find_library(MODELIO ModelIO REQUIRED)
    target_link_libraries(libslic3r PRIVATE ${FOUNDATION} ${MODELIO})
endif ()

if (TARGET OpenVDB::openvdb)
    target_link_libraries(libslic3r PRIVATE OpenVDB::openvdb)
endif()

# Ultra: QuadriFlow backs the quad remesher. QuadRemesh.cpp is compiled either way -
# without the define it provides refusing stubs, so GUI code needs no #ifdef - and
# SLIC3R_QUAD_REMESH is PUBLIC so the GUI and the tests see the same answer from
# quad_remesh_available() that libslic3r was built with.
if (SLIC3R_QUAD_REMESH AND TARGET QuadriFlow::quadriflow)
    target_link_libraries(libslic3r PRIVATE QuadriFlow::quadriflow)
    target_compile_definitions(libslic3r PUBLIC SLIC3R_QUAD_REMESH)
endif ()

# Texture-to-Multicolor: PUBLIC so the GUI (TextureImportDialog, Plater, the .fbx file type) and
# the tests compile the feature in or out together with libslic3r.
if (SLIC3R_TEXTURE_IMPORT)
    target_link_libraries(libslic3r PRIVATE assimp::assimp)
    target_compile_definitions(libslic3r PUBLIC SLIC3R_TEXTURE_IMPORT)
endif ()

if(WIN32)
    target_link_libraries(libslic3r PRIVATE Psapi.lib)
endif()

if(SLIC3R_PROFILE)
    target_link_libraries(libslic3r PRIVATE Shiny)
endif()

if (SLIC3R_PCH AND NOT SLIC3R_SYNTAXONLY)
    add_precompiled_header(libslic3r pchheader.hpp FORCEINCLUDE)
elseif (SLIC3R_UNITY_BUILD AND MSVC)
    # A unity build without the PCH (a compiler cache cannot cache /Yc /Yu compiles) still starts
    # every translation unit with pchheader.hpp, so the batches see the same Windows macros and
    # include order as the PCH build instead of whatever their first source happened to include.
    target_compile_options(libslic3r PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/FI${CMAKE_CURRENT_SOURCE_DIR}/pchheader.hpp>")
endif ()

# Sentry crash reporting integration
if (SLIC3R_SENTRY)
    target_compile_definitions(libslic3r PUBLIC SLIC3R_SENTRY)
    target_link_libraries(libslic3r PUBLIC sentry::sentry)
endif()
