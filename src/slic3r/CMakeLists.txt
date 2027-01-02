cmake_minimum_required(VERSION 3.13)
project(libslic3r_gui)

include(PrecompiledHeader)

set(SLIC3R_GUI_SOURCES
    Config/Snapshot.cpp
    Config/Snapshot.hpp
    Config/Version.cpp
    Config/Version.hpp
    GUI/2DBed.cpp
    GUI/2DBed.hpp
    GUI/3DBed.cpp
    GUI/3DBed.hpp
    GUI/3DScene.cpp
    GUI/3DScene.hpp
    GUI/AboutDialog.cpp
    GUI/AboutDialog.hpp
    GUI/AccountStatus.cpp
    GUI/AccountStatus.hpp
    GUI/AmsMappingPopup.cpp
    GUI/AmsMappingPopup.hpp
    GUI/AMSMaterialsSetting.cpp
    GUI/AMSMaterialsSetting.hpp
    GUI/AmsFilamentOrder.hpp
    GUI/AmsDialogPlacement.hpp
    GUI/FavoriteFilaments.hpp
    GUI/FavoritePresets.hpp
    GUI/FavoriteFilamentsUI.hpp
    GUI/AMSSetting.cpp
    GUI/AMSSetting.hpp
    GUI/AmsWidgets.cpp
    GUI/AmsWidgets.hpp
    GUI/Auxiliary.cpp
    GUI/AuxiliaryDataViewModel.cpp
    GUI/AuxiliaryDataViewModel.hpp
    GUI/AuxiliaryDialog.cpp
    GUI/AuxiliaryDialog.hpp
    GUI/Auxiliary.hpp
    GUI/BackgroundSlicingProcess.cpp
    GUI/BackgroundSlicingProcess.hpp
    GUI/BBLStatusBarBind.cpp
    GUI/BBLStatusBarBind.hpp
    GUI/BBLStatusBar.cpp
    GUI/BBLStatusBar.hpp
    GUI/BBLStatusBarSend.cpp
    GUI/BBLStatusBarSend.hpp
    GUI/BlenderBridge.cpp
    GUI/BlenderBridge.hpp
    GUI/ExternalEditorBridge.cpp
    GUI/ExternalEditorBridge.hpp
    GUI/FreeCADBridge.cpp
    GUI/FreeCADBridge.hpp
    GUI/BBLTopbar.cpp
    GUI/BBLTopbar.hpp
    GUI/BedShapeDialog.cpp
    GUI/BedShapeDialog.hpp
    GUI/BindDialog.cpp
    GUI/BindDialog.hpp
    GUI/BitmapCache.cpp
    GUI/BitmapCache.hpp
    GUI/BitmapComboBox.cpp
    GUI/BitmapComboBox.hpp
    GUI/BonjourDialog.cpp
    GUI/BonjourDialog.hpp
    GUI/CrealityDiscoveryDialog.cpp
    GUI/CrealityDiscoveryDialog.hpp
    GUI/calib_dlg.cpp
    GUI/calib_dlg.hpp
    GUI/Calibration.cpp
    GUI/CalibrationButton.hpp
    GUI/Calibration.hpp
    GUI/CalibrationPanel.cpp
    GUI/CalibrationPanel.hpp
    GUI/CalibrationWizardCaliPage.cpp
    GUI/CalibrationWizardCaliPage.hpp
    GUI/CalibrationWizard.cpp
    GUI/CalibrationWizard.hpp
    GUI/CalibrationWizardPage.cpp
    GUI/CalibrationWizardPage.hpp
    GUI/CalibrationWizardPresetPage.cpp
    GUI/CalibrationWizardPresetPage.hpp
    GUI/CalibrationWizardSavePage.cpp
    GUI/CalibrationWizardSavePage.hpp
    GUI/CalibrationWizardStartPage.cpp
    GUI/CalibrationWizardStartPage.hpp
    GUI/CaliHistoryDialog.cpp
    GUI/CaliHistoryDialog.hpp
    GUI/Camera.cpp
    GUI/Camera.hpp
    GUI/CameraPopup.cpp
    GUI/CameraPopup.hpp
    GUI/CameraUtils.cpp
    GUI/CameraUtils.hpp
    GUI/AgentMenu.cpp
    GUI/AgentMenu.hpp
    GUI/AgentPicker.cpp
    GUI/AgentPicker.hpp
    GUI/AgentPointer.cpp
    GUI/AgentPointer.hpp
    GUI/AgentRegions.hpp
    GUI/CanvasInput.hpp
    GUI/ApplyTransformDialog.cpp
    GUI/ApplyTransformDialog.hpp
    GUI/CloneDialog.cpp
    GUI/CloneDialog.hpp
    GUI/FillBedDialog.cpp
    GUI/FillBedDialog.hpp
    GUI/HeightPatternDialog.cpp
    GUI/HeightPatternDialog.hpp
    GUI/GcodeCompareDialog.cpp
    GUI/GcodeCompareDialog.hpp
    GUI/GcodeSyncDialog.cpp
    GUI/GcodeSyncDialog.hpp
    GUI/StartupSoundDialog.cpp
    GUI/StartupSoundDialog.hpp
    GUI/GUI_ObjectHeightPattern.cpp
    GUI/RemeshDialog.cpp
    GUI/RemeshDialog.hpp
    GUI/RoundDialog.cpp
    GUI/RoundDialog.hpp
    GUI/QuadRemeshDialog.cpp
    GUI/QuadRemeshDialog.hpp
    GUI/SliceBakeDialog.cpp
    GUI/SliceBakeDialog.hpp
    GUI/StabilizerBakeDialog.cpp
    GUI/StabilizerBakeDialog.hpp
    GUI/FinBakeDialog.cpp
    GUI/FinBakeDialog.hpp
    GUI/ImageFillDialog.cpp
    GUI/ImageFillDialog.hpp
    GUI/CodeEmbossDialog.cpp
    GUI/CodeEmbossDialog.hpp
    GUI/SimpleShapeDialog.cpp
    GUI/SimpleShapeDialog.hpp
    GUI/ImageTraceDialog.cpp
    GUI/ImageTraceDialog.hpp
    GUI/ImageToObjectDialog.cpp
    GUI/ImageToObjectDialog.hpp
    GUI/SvgSplitDialog.cpp
    GUI/SvgSplitDialog.hpp
    GUI/ConfigManipulation.cpp
    GUI/ConfigManipulation.hpp
    GUI/ConfigWizard.cpp
    GUI/ConfigWizard.hpp
    GUI/ConfigWizard_private.hpp
    GUI/ConnectPrinter.cpp
    GUI/ConnectPrinter.hpp
    GUI/CreatePresetsDialog.cpp
    GUI/CreatePresetsDialog.hpp
    GUI/DailyTips.cpp
    GUI/DailyTips.hpp
    GUI/DesktopIntegrationDialog.cpp
    GUI/DesktopIntegrationDialog.hpp
    GUI/DeviceManager.cpp
    GUI/DeviceManager.hpp
    GUI/DiscordPresenceSnapshot.cpp
    GUI/DiscordPresenceSnapshot.hpp
    GUI/Downloader.cpp
    GUI/DownloaderFileGet.cpp
    GUI/DownloaderFileGet.hpp
    GUI/Downloader.hpp
    GUI/DragCanvas.cpp
    GUI/DragCanvas.hpp
    GUI/EditGCodeDialog.cpp
    GUI/EditGCodeDialog.hpp
    GUI/ExtraRenderers.cpp
    GUI/ExtraRenderers.hpp
    GUI/ExtrusionCalibration.cpp
    GUI/ExtrusionCalibration.hpp
    GUI/Field.cpp
    GUI/FlowTableField.cpp
    GUI/FlowTableField.hpp
    GUI/CalibPresetSave.cpp
    GUI/CalibPresetSave.hpp
    GUI/FirstLayerResultDialog.cpp
    GUI/FirstLayerResultDialog.hpp
    GUI/MaxFlowResultDialog.cpp
    GUI/MaxFlowResultDialog.hpp
    GUI/Field.hpp
    GUI/FilamentColorUtils.cpp
    GUI/FilamentColorUtils.hpp
    GUI/DualNozzleSliceDialog.cpp
    GUI/DualNozzleSliceDialog.hpp
    GUI/DualNozzleState.cpp
    GUI/DualNozzleState.hpp
    GUI/FilamentGroupDialog.cpp
    GUI/FilamentGroupDialog.hpp
    GUI/FlowTypeHelper.cpp
    GUI/FlowTypeHelper.hpp
    GUI/ExtruderSettingsDialog.cpp
    GUI/ExtruderSettingsDialog.hpp
    GUI/FlowVariantEdit.cpp
    GUI/FlowVariantEdit.hpp
    GUI/ExtruderSync.cpp
    GUI/ExtruderSync.hpp
    GUI/ExtruderSyncDialog.cpp
    GUI/ExtruderSyncDialog.hpp
    GUI/HighFlowCompat.cpp
    GUI/HighFlowCompat.hpp
    GUI/FileArchiveDialog.cpp
    GUI/FileArchiveDialog.hpp
    GUI/ZipCleanup.cpp
    GUI/ZipCleanup.hpp
    GUI/filamentsync/FilamentColorMapBox.cpp
    GUI/filamentsync/FilamentColorMapBox.hpp
    GUI/filamentsync/FilamentColorMapBoxGroup.cpp
    GUI/filamentsync/FilamentColorMapBoxGroup.hpp
    GUI/filamentsync/FilamentData.hpp
    GUI/filamentsync/FilamentScrollBar.cpp
    GUI/filamentsync/FilamentScrollBar.hpp
    GUI/filamentsync/FilamentSyncAlgorithm.cpp
    GUI/filamentsync/FilamentSyncAlgorithm.hpp
    GUI/filamentsync/MachineFilamentPicker.cpp
    GUI/filamentsync/MachineFilamentPicker.hpp
    GUI/filamentsync/PlaterPreview.cpp
    GUI/filamentsync/PlaterPreview.hpp
    GUI/filamentsync/SyncConfirmDialog.cpp
    GUI/filamentsync/SyncConfirmDialog.hpp
    GUI/filamentsync/SyncFilamentColorDialog.cpp
    GUI/filamentsync/SyncFilamentColorDialog.hpp
    GUI/format.hpp
    GUI/GCodeViewer.cpp
    GUI/GCodeViewer.hpp
    GUI/Gizmos/GizmoObjectManipulation.cpp
    GUI/Gizmos/GizmoObjectManipulation.hpp
    GUI/Gizmos/GLGizmoAssembly.cpp
    GUI/Gizmos/GLGizmoAssembly.hpp
    GUI/Gizmos/GLGizmoBase.cpp
    GUI/Gizmos/GLGizmoBase.hpp
    GUI/Gizmos/GLGizmoBrimEars.cpp
    GUI/Gizmos/GLGizmoBrimEars.hpp
    GUI/Gizmos/GLGizmoCut.cpp
    GUI/Gizmos/GLGizmoCut.hpp
    GUI/Gizmos/GLGizmoEmboss.cpp
    GUI/Gizmos/GLGizmoEmboss.hpp
    GUI/Gizmos/EmbossFaceList.hpp
    GUI/Gizmos/EmbossInsert.cpp
    GUI/Gizmos/EmbossInsert.hpp
    GUI/Gizmos/EmbossTransformHandles.cpp
    GUI/Gizmos/EmbossTransformHandles.hpp
    #GUI/Gizmos/GLGizmoFaceDetector.cpp
    #GUI/Gizmos/GLGizmoFaceDetector.hpp
    GUI/Gizmos/GLGizmoFdmSupports.cpp
    GUI/Gizmos/GLGizmoFdmSupports.hpp
    GUI/Gizmos/GLGizmoFlatten.cpp
    GUI/Gizmos/GLGizmoFlatten.hpp
    GUI/Gizmos/GLGizmoFuzzySkin.cpp
    GUI/Gizmos/GLGizmoFuzzySkin.hpp
    GUI/Gizmos/GLGizmoInset.cpp
    GUI/Gizmos/GLGizmoInset.hpp
    GUI/Gizmos/GLGizmoNoTopLayers.cpp
    GUI/Gizmos/GLGizmoNoTopLayers.hpp
    #GUI/Gizmos/GLGizmoHollow.cpp
    #GUI/Gizmos/GLGizmoHollow.hpp
    GUI/Gizmos/GLGizmoMeasure.cpp
    GUI/Gizmos/GLGizmoMeasure.hpp
    GUI/Gizmos/GizmoVolumeRefs.hpp
    GUI/Gizmos/GizmoRectangleSelection.hpp
    GUI/Gizmos/GizmoViewSize.hpp
    GUI/Gizmos/GLGizmoMeshBoolean.cpp
    GUI/Gizmos/GLGizmoMeshBoolean.hpp
    GUI/Gizmos/GLGizmoMmuSegmentation.cpp
    GUI/Gizmos/GLGizmoMmuSegmentation.hpp
    GUI/Gizmos/GLGizmoMmuSegmentationAirbrush.cpp
    GUI/Gizmos/GLGizmoAlignment.cpp
    GUI/Gizmos/GLGizmoAlignment.hpp
    GUI/Gizmos/GLGizmoMove.cpp
    GUI/Gizmos/GLGizmoMove.hpp
    GUI/Gizmos/GLGizmoPainterBase.cpp
    GUI/Gizmos/GLGizmoPainterBase.hpp
    GUI/Gizmos/GLGizmoRotate.cpp
    GUI/Gizmos/GLGizmoRotate.hpp
    GUI/Gizmos/GLGizmoScale.cpp
    GUI/Gizmos/GLGizmoScale.hpp
    GUI/Gizmos/GLGizmosCommon.cpp
    GUI/Gizmos/GLGizmosCommon.hpp
    GUI/Gizmos/FacetPicker.cpp
    GUI/Gizmos/FacetPicker.hpp
    GUI/Gizmos/GLGizmoSeam.cpp
    GUI/Gizmos/GLGizmoSeam.hpp
    GUI/Gizmos/GLGizmoEdit.cpp
    GUI/Gizmos/GLGizmoEdit.hpp
    GUI/Gizmos/GLGizmoCadFillet.cpp
    GUI/Gizmos/GLGizmoCadFillet.hpp
    GUI/Gizmos/GLGizmoSplitToFit.cpp
    GUI/Gizmos/GLGizmoSplitToFit.hpp
    GUI/Gizmos/GLGizmoPaintSplit.cpp
    GUI/Gizmos/GLGizmoPaintSplit.hpp
    GUI/Gizmos/GLGizmoSculpt.cpp
    GUI/Gizmos/GLGizmoSculpt.hpp
    GUI/Gizmos/GLGizmoSimplify.cpp
    GUI/Gizmos/GLGizmoSimplify.hpp
    #GUI/Gizmos/GLGizmoSlaSupports.cpp
    #GUI/Gizmos/GLGizmoSlaSupports.hpp
    GUI/Gizmos/GLGizmosManager.cpp
    GUI/Gizmos/GLGizmosManager.hpp
    GUI/Gizmos/GLGizmoSVG.cpp
    GUI/Gizmos/GLGizmoSVG.hpp
    GUI/Gizmos/GLGizmoTextureDisplacement.cpp
    GUI/Gizmos/GLGizmoTextureDisplacement.hpp
    GUI/Gizmos/GLGizmoUtils.cpp
    GUI/Gizmos/GLGizmoUtils.hpp
    #GUI/Gizmos/GLGizmoText.cpp
    #GUI/Gizmos/GLGizmoText.hpp
    GUI/GLCanvas3D.cpp
    GUI/GLCanvas3D.hpp
    GUI/RightUpSelect.hpp
    GUI/SequentialPrintClearance.hpp
    GUI/GLModel.cpp
    GUI/SurfaceCollisionView.cpp
    GUI/SurfaceCollisionView.hpp
    GUI/GLModel.hpp
    GUI/GLSelectionRectangle.cpp
    GUI/GLSelectionRectangle.hpp
    GUI/GLShader.cpp
    GUI/GLShader.hpp
    GUI/GLShadersManager.cpp
    GUI/GLShadersManager.hpp
    GUI/GLTexture.cpp
    GUI/GLTexture.hpp
    GUI/GLToolbar.cpp
    GUI/GLToolbar.hpp
    GUI/DarkModeBackground.cpp
    GUI/DarkModeBackground.hpp
    GUI/GUI_App.cpp
    GUI/GUI_App.hpp
    GUI/SplashAnimation.hpp
    GUI/GUI_AuxiliaryList.cpp
    GUI/GUI_AuxiliaryList.hpp
    GUI/GUI_Colors.cpp
    GUI/GUI_Colors.hpp
    GUI/GUI.cpp
    GUI/GUI_Factories.cpp
    GUI/GUI_Factories.hpp
    GUI/GUI_Geometry.cpp
    GUI/GUI_Geometry.hpp
    GUI/GUI.hpp
    GUI/GUI_Init.cpp
    GUI/GUI_Init.hpp
    GUI/GUI_ObjectLayers.cpp
    GUI/GUI_ObjectLayers.hpp
    GUI/GUI_ObjectList.cpp
    GUI/GUI_ObjectList.hpp
    GUI/GUI_ObjectSettings.cpp
    GUI/GUI_ObjectSettings.hpp
    GUI/GUI_ObjectTable.cpp
    GUI/GUI_ObjectTable.hpp
    GUI/GUI_ObjectTableSettings.cpp
    GUI/GUI_ObjectTableSettings.hpp
    GUI/GUI_Preview.cpp
    GUI/GUI_Preview.hpp
    GUI/MainTabs.hpp
    GUI/TabVisibility.hpp
    GUI/ProjectSessions.hpp
    GUI/ProjectStrip.cpp
    GUI/ProjectStrip.hpp
    GUI/Showcase/ShowcaseBlenderExport.cpp
    GUI/Showcase/ShowcaseCallouts.cpp
    GUI/Showcase/ShowcaseCallouts.hpp
    GUI/Showcase/ShowcaseHdriDialog.cpp
    GUI/Showcase/ShowcaseHdriDialog.hpp
    GUI/Showcase/ShowcaseRenderer.cpp
    GUI/Showcase/ShowcaseRenderer.hpp
    GUI/Showcase/ShowcaseTextures.cpp
    GUI/Showcase/ShowcaseTextures.hpp
    GUI/Showcase/ShowcaseView.cpp
    GUI/Showcase/ShowcaseView.hpp
    GUI/Showcase/ShowcaseViewVideo.cpp
    GUI/Showcase/ShowcaseViewPath.cpp
    GUI/Showcase/ShowcaseVideoSinks.hpp
    GUI/Showcase/ShowcaseWatermark.cpp
    GUI/Showcase/ShowcaseWatermark.hpp
    GUI/GUI_Utils.cpp
    GUI/GUI_Utils.hpp
    GUI/HintNotification.cpp
    GUI/HintNotification.hpp
    GUI/HMS.cpp
    GUI/HMS.hpp
    GUI/PrintErrorCommands.cpp
    GUI/PrintErrorCommands.hpp
    GUI/AmsDualLayout.cpp
    GUI/AmsDualLayout.hpp
    GUI/AmsDrying.cpp
    GUI/AmsDrying.hpp
    GUI/AmsTypes.hpp
    GUI/AMSDryCtrlDialog.cpp
    GUI/AMSDryCtrlDialog.hpp
    GUI/AmsUiPreview.cpp
    GUI/AmsUiPreview.hpp
    GUI/HMSPanel.cpp
    GUI/HMSPanel.hpp
    GUI/HttpServer.cpp
    GUI/HttpServer.hpp
    GUI/PageServerSecurity.cpp
    GUI/PageServerSecurity.hpp
    GUI/UntrustedSettingsGuard.cpp
    GUI/UntrustedSettingsGuard.hpp
    GUI/CustomModelsMenu.cpp
    GUI/CustomModelsMenu.hpp
    GUI/I18N.cpp
    GUI/I18N.hpp
    GUI/IconManager.cpp
    GUI/IconManager.hpp
    GUI/ImageGrid.cpp
    GUI/ImageGrid.h
    GUI/ImGuiFontRanges.cpp
    GUI/ImGuiFontRanges.hpp
    GUI/ImGuiWrapper.cpp
    GUI/ImGuiWrapper.hpp
    GUI/IMSlider.cpp
    GUI/IMSlider.hpp
    GUI/IMToolbar.cpp
    GUI/IMToolbar.hpp
    GUI/PlateButtons.hpp
    GUI/InstanceCheck.cpp
    GUI/InstanceCheck.hpp
    GUI/Jobs/ArrangeJob.cpp
    GUI/Jobs/ArrangeJob.hpp
    GUI/Jobs/BevelJob.cpp
    GUI/Jobs/BevelJob.hpp
    GUI/Jobs/BindJob.cpp
    GUI/Jobs/BindJob.hpp
    GUI/Jobs/BoostThreadWorker.cpp
    GUI/Jobs/BoostThreadWorker.hpp
    GUI/Jobs/BusyCursorJob.hpp
    GUI/Jobs/SliceBakeJob.cpp
    GUI/Jobs/SliceBakeJob.hpp
    GUI/Jobs/InsetPermanentJob.cpp
    GUI/Jobs/InsetPermanentJob.hpp
    GUI/Jobs/StabilizerBakeJob.cpp
    GUI/Jobs/StabilizerBakeJob.hpp
    GUI/Jobs/FinBakeJob.cpp
    GUI/Jobs/FinBakeJob.hpp
    GUI/Jobs/SplitToFitJob.cpp
    GUI/Jobs/SplitToFitJob.hpp
    GUI/Jobs/PaintSplitJob.cpp
    GUI/Jobs/PaintSplitJob.hpp
    GUI/Jobs/SeamAutoPaintJob.cpp
    GUI/Jobs/SeamAutoPaintJob.hpp
    GUI/Jobs/QuadRemeshJob.cpp
    GUI/Jobs/QuadRemeshJob.hpp
    GUI/Jobs/CreateFontNameImageJob.cpp
    GUI/Jobs/CreateFontNameImageJob.hpp
    GUI/Jobs/CreateFontStyleImagesJob.cpp
    GUI/Jobs/CreateFontStyleImagesJob.hpp
    GUI/Jobs/EmbossJob.cpp
    GUI/Jobs/EmbossJob.hpp
    GUI/Jobs/FillBedJob.cpp
    GUI/Jobs/FillBedJob.hpp
    GUI/Jobs/Job.hpp
    GUI/Jobs/NotificationProgressIndicator.cpp
    GUI/Jobs/NotificationProgressIndicator.hpp
    GUI/Jobs/OAuthJob.cpp
    GUI/Jobs/OAuthJob.hpp
    GUI/Jobs/OrientJob.cpp
    GUI/Jobs/OrientJob.hpp
    GUI/Jobs/PlaterWorker.hpp
    GUI/Jobs/PrintJob.cpp
    GUI/Jobs/PrintJob.hpp
    GUI/Jobs/ProgressIndicator.hpp
    GUI/Jobs/RotoptimizeJob.cpp
    GUI/Jobs/RotoptimizeJob.hpp
    GUI/Jobs/SendJob.cpp
    GUI/Jobs/SendJob.hpp
    GUI/Jobs/SLAImportDialog.hpp
    GUI/Jobs/SLAImportJob.cpp
    GUI/Jobs/SLAImportJob.hpp
    GUI/Jobs/TextureDisplacementBakeJob.cpp
    GUI/Jobs/TextureDisplacementBakeJob.hpp
    GUI/Jobs/TextureDisplacementPrepareJob.cpp
    GUI/Jobs/TextureDisplacementPrepareJob.hpp
    GUI/Jobs/TextureDisplacementDebugJob.cpp
    GUI/Jobs/TextureDisplacementDebugJob.hpp
    GUI/Jobs/TextureDisplacementPreviewJob.cpp
    GUI/Jobs/TextureDisplacementPreviewJob.hpp
    GUI/Jobs/ThreadSafeQueue.hpp
    GUI/Jobs/Worker.hpp
    GUI/KBShortcutsDialog.cpp
    GUI/KBShortcutsDialog.hpp
    GUI/LibVGCode/LibVGCodeWrapper.cpp
    GUI/LibVGCode/LibVGCodeWrapper.hpp
    GUI/MainFrame.cpp
    GUI/MainFrame.hpp
    GUI/PrintSelectKeys.hpp
    GUI/LazyPanelHolder.hpp
    GUI/MarkdownTip.cpp
    GUI/MarkdownTip.hpp
    GUI/MediaFilePanel.cpp
    GUI/MediaFilePanel.h
    GUI/MediaPlayCtrl.cpp
    GUI/MediaPlayCtrl.h
    GUI/MeshUtils.cpp
    GUI/MeshUtils.hpp
    GUI/ModelMall.cpp
    GUI/ModelMall.hpp
    GUI/MonitorBasePanel.cpp
    GUI/MonitorBasePanel.h
    GUI/Monitor.cpp
    GUI/Monitor.hpp
    GUI/SliceCompare/CompareCanvas.cpp
    GUI/SliceCompare/CompareCanvas.hpp
    GUI/SliceCompare/SliceCompareFrame.cpp
    GUI/SliceCompare/SliceCompareFrame.hpp
    GUI/MonitorPage.cpp
    GUI/MonitorPage.hpp
    GUI/Mouse3DController.cpp
    GUI/Mouse3DController.hpp
    GUI/MsgDialog.cpp
    GUI/MsgDialog.hpp
    GUI/MultiAceSendDialog.cpp
    GUI/MultiAceSendDialog.hpp
    GUI/SupportGroupsDialog.cpp
    GUI/SupportGroupsDialog.hpp
    GUI/SupportSetEditDialog.cpp
    GUI/SupportSetEditDialog.hpp
    GUI/MultiMachine.cpp
    GUI/MultiMachine.hpp
    GUI/MultiMachineManagerPage.cpp
    GUI/MultiMachineManagerPage.hpp
    GUI/MultiMachinePage.cpp
    GUI/MultiMachinePage.hpp
    GUI/MultiPrintJob.cpp
    GUI/MultiPrintJob.hpp
    GUI/MultiSendMachineModel.cpp
    GUI/MultiSendMachineModel.hpp
    GUI/MultiTaskManagerPage.cpp
    GUI/MultiTaskManagerPage.hpp
    GUI/MultiTaskModel.cpp
    GUI/MultiTaskModel.hpp
    GUI/NetworkTestDialog.cpp
    GUI/NetworkTestDialog.hpp
    GUI/FirewallCheckDialog.cpp
    GUI/FirewallCheckDialog.hpp
    GUI/BambuSetupNoticeDialog.cpp
    GUI/BambuSetupNoticeDialog.hpp
    GUI/Notebook.cpp
    GUI/TabVisibilityPopup.cpp
    GUI/TabVisibilityPopup.hpp
    GUI/Notebook.hpp
    GUI/NotificationManager.cpp
    GUI/NotificationManager.hpp
    GUI/OAuthDialog.cpp
    GUI/OAuthDialog.hpp
    GUI/MixedFilamentDialog.cpp
    GUI/MixedFilamentDialog.hpp
    GUI/MixedFilamentBatchDialog.cpp
    GUI/MixedFilamentBatchDialog.hpp
    GUI/MixedGradientSelector.hpp
    GUI/MixedGradientSelector.cpp
    GUI/MixedGradientCurveEditor.hpp
    GUI/MixedGradientCurveEditor.cpp
    GUI/MixedGradientStopsEditor.hpp
    GUI/MixedGradientStopsEditor.cpp
    GUI/MixedColorMatchPanel.cpp
    GUI/MixedColorMatchPanel.hpp
    GUI/MixedColorMatchHelpers.hpp
    GUI/MixedColorMatchHelpers.cpp
    GUI/MixedFilamentColorMapPanel.hpp
    GUI/MixedFilamentColorMapPanel.cpp
    GUI/MixedFilamentBadge.cpp
    GUI/MixedFilamentBadge.hpp
    GUI/MixedSublayerUi.cpp
    GUI/MixedSublayerUi.hpp
    GUI/ObjColorDialog.cpp
    GUI/ObjColorDialog.hpp
    GUI/FilamentColorDialog.cpp
    GUI/FilamentColorDialog.hpp
    GUI/FilamentColourPicker.cpp
    GUI/FilamentColourPicker.hpp
    GUI/ObjectDataViewModel.cpp
    GUI/ObjectDataViewModel.hpp
    GUI/OG_CustomCtrl.cpp
    GUI/OG_CustomCtrl.hpp
    GUI/OpenGLManager.cpp
    GUI/OpenGLManager.hpp
    GUI/OptionsGroup.cpp
    GUI/OptionsGroup.hpp
    GUI/ParamsDialog.cpp
    GUI/ParamsDialog.hpp
    GUI/ParamsPanel.cpp
    GUI/SettingsPageIcons.hpp
    GUI/SettingsPageTabs.cpp
    GUI/SettingsPageTabs.hpp
    GUI/SettingsPageStrip.hpp
    GUI/SettingsViewSelector.cpp
    GUI/SettingsViewSelector.hpp
    GUI/ParamsPanel.hpp
    GUI/PartPlate.cpp
    GUI/PartPlate.hpp
    GUI/PrintModePanel.cpp
    GUI/PrintModePanel.hpp
    GUI/BedTexturePool.hpp
    GUI/PlateRecentre.hpp
    GUI/PhysicalPrinterDialog.cpp
    GUI/PhysicalPrinterDialog.hpp
    GUI/Plater.cpp
    GUI/Plater.hpp
    GUI/PlateSettingsDialog.cpp
    GUI/PlateSettingsDialog.hpp
    GUI/PlatePrintHistoryDialog.cpp
    GUI/PlatePrintHistoryDialog.hpp
    GUI/PlatePrintHistoryRecorder.cpp
    GUI/PlatePrintHistoryRecorder.hpp
    GUI/Preferences.cpp
    GUI/Preferences.hpp
    GUI/PresetMirror.cpp
    GUI/PresetMirror.hpp
    GUI/PresetMirrorCore.cpp
    GUI/PresetMirrorCore.hpp
    GUI/PresetComboBoxes.cpp
    GUI/PresetComboBoxes.hpp
    GUI/PresetHints.cpp
    GUI/PresetHints.hpp
    GUI/PrimitiveSizeDialog.cpp
    GUI/PrimitiveSizeDialog.hpp
    GUI/PrinterCloudAuthDialog.cpp
    GUI/PrinterCloudAuthDialog.hpp
    GUI/Printer/PrinterFileSystem.cpp
    GUI/Printer/PrinterFileSystem.h
    GUI/Printer/IFileGridModel.h
    GUI/Printer/RemoteFileGridModel.cpp
    GUI/Printer/RemoteFileGridModel.h
    GUI/PrinterStoragePanel.cpp
    GUI/PrinterStoragePanel.hpp
    GUI/PrinterWebView.cpp
    GUI/PrinterWebView.hpp
    GUI/StreamPanel.cpp
    GUI/StreamPanel.hpp
    GUI/PrintersPanel.cpp
    GUI/PrinterRowsBridge.cpp
    GUI/PrinterRowsBridge.hpp
    GUI/PrintersPanel.hpp
    GUI/WorkListPanel.cpp
    GUI/WorkListPanel.hpp
    GUI/HomePanel.cpp
    GUI/ModelBrowserPanel.cpp
    GUI/Theme.cpp
    GUI/Theme.hpp
    GUI/WindowColourStash.cpp
    GUI/WindowColourStash.hpp
    GUI/ThemesPage.cpp
    GUI/ThemesPage.hpp
    GUI/HomePanel.hpp
    GUI/ModelBrowserPanel.hpp
    GUI/HomeVendors.cpp
    GUI/HomeVendors.hpp
    GUI/HomeVaults.cpp
    GUI/HomeVaults.hpp
    GUI/HomeDownload.cpp
    GUI/HomeDownload.hpp
    GUI/BambuCamRelay.cpp
    GUI/BambuCamRelay.hpp
    GUI/ElegooCamRelay.cpp
    GUI/ElegooCamRelay.hpp
    GUI/RemoteAccess.cpp
    GUI/Mcp/AutomationRuntime.cpp
    GUI/Mcp/AutomationRuntime.hpp
    GUI/Mcp/AutomationRuntimePtr.hpp
    GUI/Mcp/LayerShape.cpp
    GUI/Mcp/LayerShape.hpp
    GUI/Mcp/McpEndpoint.cpp
    GUI/Mcp/McpEndpoint.hpp
    GUI/Mcp/McpTools.hpp
    GUI/Mcp/MenuWalk.cpp
    GUI/Mcp/MenuWalk.hpp
    GUI/Mcp/ModalTracker.cpp
    GUI/Mcp/ModalTracker.hpp
    GUI/Mcp/Tools/AppTools.cpp
    GUI/Mcp/Tools/GuiTools.cpp
    GUI/Mcp/Tools/HeldTools.cpp
    GUI/Mcp/Tools/ObjectTools.cpp
    GUI/Mcp/Tools/PlateTools.cpp
    GUI/Mcp/Tools/PresetTools.cpp
    GUI/Mcp/Tools/PreviewTools.cpp
    GUI/Mcp/Tools/PretendPrinterTools.cpp
    GUI/Mcp/Tools/PrivateHubTools.cpp
    GUI/Mcp/Tools/ProjectTools.cpp
    GUI/Mcp/Tools/ReachTools.cpp
    GUI/Mcp/Tools/SampleTools.cpp
    GUI/Mcp/Tools/SceneTools.cpp
    GUI/Mcp/Tools/HeightRangeTools.cpp
    GUI/Mcp/Tools/ExportTools.cpp
    GUI/Mcp/Tools/PaintingTools.cpp
    GUI/Mcp/McpReachKeys.cpp
    GUI/Mcp/Tools/ViewTools.cpp
    GUI/Mcp/Tools/WebTools.cpp
    GUI/Mcp/Tools/CanvasTools.cpp
    GUI/Mcp/Tools/PaintStates.hpp
    GUI/Mcp/UiInspector.cpp
    GUI/Mcp/UiInspector.hpp
    GUI/PersonOnly.cpp
    GUI/PersonOnly.hpp
    GUI/Mcp/UiRefs.cpp
    GUI/Mcp/UiRefs.hpp
    GUI/Mcp/WindowCapture.cpp
    GUI/Mcp/WindowCapture.hpp
    GUI/Mcp/Tools/ToolsCommon.cpp
    GUI/RemoteAccess.hpp
    GUI/RemoteControl.cpp
    GUI/RemoteControl.hpp
    GUI/LanReconnectLadder.hpp
    GUI/LanAccessCodeWatch.hpp
    GUI/PopupRowIcons.hpp
    GUI/PopupDeviceSort.hpp
    GUI/BambuCloudWatch.hpp
    GUI/FirstRequestGate.hpp
    GUI/SsdpConnectType.hpp
    GUI/BambuNetInfo.hpp
    GUI/BindListRefresh.hpp
    GUI/RemoteEvents.cpp
    GUI/RemoteEvents.hpp
    GUI/RemoteSend.cpp
    GUI/RemoteSend.hpp
    GUI/RemotePaintV1.cpp
    GUI/RemotePaintV1.hpp
    GUI/RemoteSliceV1.cpp
    GUI/RemoteSliceV1.hpp
    GUI/AmsMatch.cpp
    GUI/AmsMatch.hpp
    GUI/BambuSendMapping.cpp
    GUI/BambuSendMapping.hpp
    GUI/BambuReprint.cpp
    GUI/BambuReprint.hpp
    GUI/GcodeArchive.cpp
    GUI/GcodeArchive.hpp
    GUI/PrinterTimelapse.cpp
    GUI/PrinterTimelapse.hpp
    GUI/RemoteTimelapse.cpp
    GUI/RemoteTimelapse.hpp
    GUI/RemoteSnapmaker.cpp
    GUI/RemoteSnapmaker.hpp
    GUI/SnapmakerAccount.cpp
    GUI/SnapmakerAccount.hpp
    GUI/SnapmakerCloudRoute.cpp
    GUI/SnapmakerCloudRoute.hpp
    GUI/SnapmakerLan.cpp
    GUI/U1LanRoute.cpp
    GUI/U1LanRoute.hpp
    GUI/U1WsRoute.cpp
    GUI/U1WsRoute.hpp
    GUI/SnapmakerTaskConfig.hpp
    GUI/SnapmakerTaskConfig.cpp
    GUI/WizardNetworking.hpp
    GUI/WizardNetworking.cpp
    GUI/PluginGuard.hpp
    GUI/PluginGuard.cpp
    GUI/BambuSendDiagnosis.hpp
    GUI/BambuSendDiagnosis.cpp
    GUI/DeviceModelCode.hpp
    GUI/DeviceModelCode.cpp
    GUI/NozzleInfo.hpp
    GUI/NozzleTempRows.hpp
    GUI/ToolTempLayout.hpp
    GUI/BambuRackTemps.hpp
    GUI/DeviceControls.hpp
    GUI/BambuFans.hpp
    GUI/ChamberLights.hpp
    GUI/BirdsEyeCamera.hpp
    GUI/FilamentCommands.hpp
    GUI/SnapmakerLan.hpp
    GUI/U1AccountLink.cpp
    GUI/U1AccountLink.hpp
    GUI/U1AccountSend.cpp
    GUI/U1AccountSend.hpp
    GUI/U1DeviceTab.cpp
    GUI/U1DeviceTab.hpp
    GUI/U1LanLink.cpp
    GUI/U1LanLink.hpp
    GUI/U1Page.cpp
    GUI/U1Page.hpp
    GUI/U1PageBridge.cpp
    GUI/U1PageBridge.hpp
    GUI/U1LanSend.cpp
    GUI/U1LanSend.hpp
    GUI/U1Printers.cpp
    GUI/U1Printers.hpp
    GUI/RemoteHub.cpp
    GUI/RemoteHub.hpp
    GUI/HubEventDedupe.hpp
    GUI/LoginTicketGate.hpp
    GUI/HubPushOwner.hpp
    GUI/RemoteNotify.cpp
    GUI/RemoteNotify.hpp
    GUI/WebPush.cpp
    GUI/WebPush.hpp
    GUI/AppPush.cpp
    GUI/AppPush.hpp
    GUI/AppPushProvider.hpp
    GUI/ApnsProvider.cpp
    GUI/FcmProvider.cpp
    GUI/HostedPush.hpp
    GUI/HostedProvider.cpp
    GUI/PushIds.cpp
    GUI/PushIds.hpp
    GUI/LiveActivityPush.cpp
    GUI/LiveActivityPush.hpp
    GUI/PrintHostDialogs.cpp
    GUI/PrintHostDialogs.hpp
    GUI/ElegooCanvasUI.cpp
    GUI/ElegooCanvasUI.hpp
    GUI/PrintHostDevicesDialog.cpp
    GUI/PrintHostDevicesDialog.hpp
    GUI/CostsDialog.cpp
    GUI/CostsDialog.hpp
    GUI/FilamentNozzleValuesDialog.cpp
    GUI/FilamentNozzleValuesDialog.hpp
    GUI/PrintOptionsDialog.cpp
    GUI/PrintOptionsDialog.hpp
    GUI/PrivacyUpdateDialog.cpp
    GUI/PrivacyUpdateDialog.hpp
    GUI/ProgressStatusBar.cpp
    GUI/ProgressStatusBar.hpp
    GUI/Project.cpp
    GUI/ProjectDirtyStateManager.cpp
    GUI/ProjectDirtyStateManager.hpp
    GUI/Project.hpp
    GUI/PublishDialog.cpp
    GUI/PublishDialog.hpp
    GUI/SpoolmanDialog.cpp
    GUI/SpoolmanDialog.hpp
    # Ultra: Flashforge device stack (port of Orca-Flashforge beta)
    GUI/FlashForge/FFDeviceTab.cpp
    GUI/FlashForge/FFDeviceTab.hpp
    GUI/FlashForge/FFConnectPrinter.cpp
    GUI/FlashForge/FFConnectPrinter.hpp
    GUI/FFUtils.cpp
    GUI/FFUtils.hpp
    GUI/TitleDialog.cpp
    GUI/TitleDialog.hpp
    GUI/Widgets/FFButton.cpp
    GUI/Widgets/FFButton.hpp
    GUI/Widgets/FFCheckBox.cpp
    GUI/Widgets/FFCheckBox.hpp
    GUI/Widgets/FFPopupWindow.cpp
    GUI/Widgets/FFPopupWindow.hpp
    GUI/Widgets/FFScrollButton.cpp
    GUI/Widgets/FFScrollButton.hpp
    GUI/Widgets/FFToggleButton.cpp
    GUI/Widgets/FFToggleButton.hpp
    GUI/Widgets/NewTempInput.cpp
    GUI/Widgets/NewTempInput.hpp
    GUI/FlashForge/AmsMappingWidgets.cpp
    GUI/FlashForge/AmsMappingWidgets.hpp
    GUI/FlashForge/ComCommand.cpp
    GUI/FlashForge/ComCommand.hpp
    GUI/FlashForge/ComCommandQue.cpp
    GUI/FlashForge/ComCommandQue.hpp
    GUI/FlashForge/ComConnection.cpp
    GUI/FlashForge/ComConnection.hpp
    GUI/FlashForge/ComThreadPool.cpp
    GUI/FlashForge/ComThreadPool.hpp
    GUI/FlashForge/ComWanConn.cpp
    GUI/FlashForge/ComWanConn.hpp
    GUI/FlashForge/DeviceData.cpp
    GUI/FlashForge/DeviceData.hpp
    GUI/FlashForge/DeviceFilterPopup.cpp
    GUI/FlashForge/DeviceFilterPopup.hpp
    GUI/FlashForge/DeviceListPanel.cpp
    GUI/FlashForge/DeviceListPanel.hpp
    GUI/FlashForge/ExportLogs.cpp
    GUI/FlashForge/ExportLogs.hpp
    GUI/FlashForge/FFDiagnostics.cpp
    GUI/FlashForge/FFDiagnostics.hpp
    GUI/FlashForge/FFAddPrinterDialog.cpp
    GUI/FlashForge/FFAddPrinterDialog.hpp
    GUI/FlashForge/FFPrinterSources.cpp
    GUI/FlashForge/FFPrinterSources.hpp
    GUI/FlashForge/FFDiagnosticsDialog.cpp
    GUI/FlashForge/FFDiagnosticsDialog.hpp
    GUI/FlashForge/FFDownloadTool.cpp
    GUI/FlashForge/FFDownloadTool.hpp
    GUI/FlashForge/FFTextCtrl.cpp
    GUI/FlashForge/FFTextCtrl.hpp
    GUI/FlashForge/FFTitleLessDialog.cpp
    GUI/FlashForge/FFTitleLessDialog.hpp
    GUI/FlashForge/FFTransientWindow.cpp
    GUI/FlashForge/FFTransientWindow.hpp
    GUI/FlashForge/FlashNetwork.h
    GUI/FlashForge/FlashNetworkIntfc.cpp
    GUI/FlashForge/FlashNetworkIntfc.h
    GUI/FlashForge/FreeInDestructor.h
    GUI/FlashForge/GuideWebPanel.cpp
    GUI/FlashForge/GuideWebPanel.h
    GUI/FlashForge/MaterialStation.cpp
    GUI/FlashForge/MaterialStation.hpp
    GUI/FlashForge/MultiComDef.hpp
    GUI/FlashForge/MultiComEvent.cpp
    GUI/FlashForge/MultiComEvent.hpp
    GUI/FlashForge/MultiComHelper.cpp
    GUI/FlashForge/MultiComHelper.hpp
    GUI/FlashForge/MultiComMgr.cpp
    GUI/FlashForge/MultiComMgr.hpp
    GUI/FlashForge/MultiComUtils.cpp
    GUI/FlashForge/MultiComUtils.hpp
    GUI/FlashForge/MultiSendMgr.cpp
    GUI/FlashForge/MultiSendMgr.hpp
    GUI/FlashForge/PasswordCtrl.cpp
    GUI/FlashForge/PasswordCtrl.hpp
    GUI/FlashForge/PrintDevLocalFileDlg.cpp
    GUI/FlashForge/PrintDevLocalFileDlg.hpp
    GUI/FlashForge/PrinterCameraPanel.cpp
    GUI/FlashForge/PrinterCameraPanel.h
    GUI/FlashForge/PrinterErrorMsgDlg.cpp
    GUI/FlashForge/PrinterErrorMsgDlg.hpp
    GUI/FlashForge/PrinterModelPanel.cpp
    GUI/FlashForge/PrinterModelPanel.hpp
    GUI/FlashForge/SingleDeviceState.cpp
    GUI/FlashForge/SingleDeviceState.hpp
    GUI/FlashForge/Singleton.hpp
    GUI/FlashForge/TimeLapseVideoPanel.cpp
    GUI/FlashForge/TimeLapseVideoPanel.hpp
    GUI/FlashForge/TimeLapseVideoPlayDlg.cpp
    GUI/FlashForge/TimeLapseVideoPlayDlg.hpp
    GUI/FlashForge/UserNameCtrl.cpp
    GUI/FlashForge/UserNameCtrl.hpp
    GUI/FlashForge/VerifyCodeCtrl.cpp
    GUI/FlashForge/VerifyCodeCtrl.hpp
    GUI/FlashForge/VideoDownloadErrorDlg.cpp
    GUI/FlashForge/VideoDownloadErrorDlg.hpp
    GUI/FlashForge/VideoFileOperatorMsgDlg.cpp
    GUI/FlashForge/VideoFileOperatorMsgDlg.hpp
    GUI/FlashForge/WaitEvent.cpp
    GUI/FlashForge/WaitEvent.hpp
    GUI/FlashForge/WanDevMaintainThd.cpp
    GUI/FlashForge/WanDevMaintainThd.hpp
    GUI/FlashForge/WanDevSendGcodeThd.cpp
    GUI/FlashForge/WanDevSendGcodeThd.hpp
    GUI/FlashForge/WanDevTokenMgr.cpp
    GUI/FlashForge/WanDevTokenMgr.hpp
    GUI/RammingChart.cpp
    GUI/RammingChart.hpp
    GUI/RecenterDialog.cpp
    GUI/RecenterDialog.hpp
    GUI/ReleaseNote.cpp
    GUI/ReleaseNote.hpp
    GUI/BindDetectGuard.hpp
    GUI/RemovableDriveManager.cpp
    GUI/RemovableDriveManager.hpp
    GUI/SavePresetDialog.cpp
    GUI/SavePresetDialog.hpp
    GUI/ScaleToVolumeDialog.cpp
    GUI/ScaleToVolumeDialog.hpp
    GUI/EmbossPicking.cpp
    GUI/EmbossPicking.hpp
    GUI/EmbossFreeTransform.cpp
    GUI/EmbossFreeTransform.hpp
    GUI/SceneRaycaster.cpp
    GUI/SceneRaycaster.hpp
    GUI/Search.cpp
    GUI/Search.hpp
    GUI/Selection.cpp
    GUI/Selection.hpp
    GUI/SelectedSingleInstance.hpp
    GUI/GizmoClipperRadius.hpp
    GUI/SelectionLocalDisplacement.hpp
    GUI/SelectMachine.cpp
    GUI/SelectMachine.hpp
    GUI/SelectMachinePop.cpp
    GUI/SelectMachinePop.hpp
    GUI/SendMultiMachinePage.cpp
    GUI/SendMultiMachinePage.hpp
    GUI/SendSystemInfoDialog.cpp
    GUI/SendSystemInfoDialog.hpp
    GUI/SendToPrinter.cpp
    GUI/SendToPrinter.hpp
    GUI/SingleChoiceDialog.cpp
    GUI/SingleChoiceDialog.hpp
    GUI/SliceInfoPanel.cpp
    GUI/SliceInfoPanel.hpp
    GUI/SliceModePopup.cpp
    GUI/SliceModePopup.hpp
    GUI/SlicingProgressNotification.cpp
    GUI/SlicingProgressNotification.hpp
    GUI/StatusPanel.cpp
    GUI/StatusPanel.hpp
    GUI/StepMeshDialog.cpp
    GUI/StepMeshDialog.hpp
    GUI/SurfaceDrag.cpp
    GUI/SurfaceDrag.hpp
    GUI/Tabbook.cpp
    GUI/Tabbook.hpp
    GUI/TabButton.cpp
    GUI/TabButton.hpp
    GUI/Tab.cpp
    GUI/Tab.hpp
    GUI/TabCustomView.cpp
    GUI/TabFolds.cpp
    GUI/CustomViewDialog.cpp
    GUI/CustomViewDialog.hpp
    GUI/TaskManager.cpp
    GUI/TaskManager.hpp
    GUI/TextLines.cpp
    GUI/TextLines.hpp
    GUI/ThumbnailView.hpp
    GUI/TextureLibrary.cpp
    GUI/TextureLibrary.hpp
    GUI/TextureProjectorFrame.cpp
    GUI/TextureProjectorFrame.hpp
    GUI/TickCode.cpp
    GUI/TickCode.hpp
    GUI/UnsavedChangesDialog.cpp
    GUI/UnsavedChangesDialog.hpp
    GUI/UpdateDialogs.cpp
    GUI/UpdateDialogs.hpp
    GUI/UpgradePanel.cpp
    GUI/UpgradePanel.hpp
    GUI/UserManager.cpp
    GUI/UserManager.hpp
    GUI/UserNotification.cpp
    GUI/UserNotification.hpp
    GUI/UVEditorCanvas.cpp
    GUI/UVEditorCanvas.hpp
    GUI/WebGuideDialog.cpp
    GUI/WebGuideDialog.hpp
    GUI/WebUserLoginDialog.cpp
    GUI/WebUserLoginDialog.hpp
    GUI/WebViewDialog.cpp
    GUI/WebViewDialog.hpp
    GUI/Widgets/AMSControl.cpp
    GUI/Widgets/AMSControl.hpp
    GUI/Widgets/AMSDualView.cpp
    GUI/Widgets/AMSDualView.hpp
    GUI/Widgets/AMSItem.cpp
    GUI/Widgets/AMSItem.hpp
    GUI/Widgets/AxisCtrlButton.cpp
    GUI/Widgets/AxisCtrlButton.hpp
    GUI/Widgets/Button.cpp
    GUI/Widgets/Button.hpp
    GUI/Widgets/CheckBox.cpp
    GUI/Widgets/CheckBox.hpp
    GUI/Widgets/ComboBox.cpp
    GUI/Widgets/ComboBox.hpp
    GUI/Widgets/DialogButtons.cpp
    GUI/Widgets/DialogButtons.hpp
    GUI/Widgets/DropDown.cpp
    GUI/Widgets/DropDown.hpp
    GUI/Widgets/ErrorMsgStaticText.cpp
    GUI/Widgets/ErrorMsgStaticText.hpp
    GUI/Widgets/FanControl.cpp
    GUI/Widgets/FanControl.hpp
    GUI/Widgets/ImageSwitchButton.cpp
    GUI/Widgets/ImageSwitchButton.hpp
    GUI/Widgets/Label.cpp
    GUI/Widgets/LabeledStaticBox.cpp
    GUI/Widgets/LabeledStaticBox.hpp
    GUI/Widgets/Label.hpp
    GUI/Widgets/PopupWindow.cpp
    GUI/Widgets/PopupWindow.hpp
    GUI/Widgets/ProgressBar.cpp
    GUI/Widgets/ProgressBar.hpp
    GUI/Widgets/ProgressDialog.cpp
    GUI/Widgets/ProgressDialog.hpp
    GUI/Widgets/RadioBox.cpp
    GUI/Widgets/RadioBox.hpp
    GUI/Widgets/RadioGroup.cpp
    GUI/Widgets/RadioGroup.hpp
    GUI/Widgets/RoundedRectangle.cpp
    GUI/Widgets/RoundedRectangle.hpp
    GUI/Widgets/Scrollbar.cpp
    GUI/Widgets/Scrollbar.hpp
    GUI/Widgets/ScrolledWindow.cpp
    GUI/Widgets/ScrolledWindow.hpp
    GUI/Widgets/SegmentedToggle.cpp
    GUI/Widgets/SegmentedToggle.hpp
    GUI/Widgets/FilamentSwatches.cpp
    GUI/Widgets/FilamentSwatches.hpp
    GUI/Widgets/NozzleStrip.cpp
    GUI/Widgets/NozzleStrip.hpp
    GUI/Widgets/SideButton.cpp
    GUI/Widgets/SideButton.hpp
    GUI/Widgets/SideMenuPopup.cpp
    GUI/Widgets/SideMenuPopup.hpp
    GUI/Widgets/SideTools.cpp
    GUI/Widgets/SideTools.hpp
    GUI/Widgets/SpinInput.cpp
    GUI/Widgets/SpinInput.hpp
    GUI/Widgets/StateColor.cpp
    GUI/Widgets/StateColor.hpp
    GUI/Widgets/StateHandler.cpp
    GUI/Widgets/StateHandler.hpp
    GUI/Widgets/StaticBox.cpp
    GUI/Widgets/StaticBox.hpp
    GUI/Widgets/SizerWindows.hpp
    GUI/Widgets/CompactColumn.cpp
    GUI/Widgets/CompactColumn.hpp
    GUI/Widgets/PressDrag.cpp
    GUI/Widgets/PressDrag.hpp
    GUI/Widgets/SidebarColumn.cpp
    GUI/Widgets/SidebarColumn.hpp
    GUI/Widgets/StaticLine.cpp
    GUI/Widgets/StaticLine.hpp
    GUI/Widgets/StepCtrl.cpp
    GUI/Widgets/StepCtrl.hpp
    GUI/Widgets/SwitchButton.cpp
    GUI/Widgets/SwitchButton.hpp
    GUI/Widgets/TabCtrl.cpp
    GUI/Widgets/TabCtrl.hpp
    GUI/Widgets/TabWrap.cpp
    GUI/Widgets/TabWrap.hpp
    GUI/Widgets/TabWrapLayout.hpp
    GUI/Widgets/TabRailLayout.hpp
    GUI/Widgets/TempFinishOnce.hpp
    GUI/Widgets/TempInput.cpp
    GUI/Widgets/TempInput.hpp
    GUI/Widgets/ToolTempList.cpp
    GUI/Widgets/ToolTempList.hpp
    GUI/Widgets/TextInput.cpp
    GUI/Widgets/TextInput.hpp
    GUI/Widgets/TextSize.hpp
    GUI/Widgets/WebView.cpp
    GUI/Widgets/WebView.hpp
    GUI/WipeTowerDialog.cpp
    GUI/SmallAreaInfillFlowCompensationDialog.cpp
    GUI/CurveEditorPanel.cpp
    GUI/CurveEditorPanelPaint.cpp
    GUI/CurveEditorPanel.hpp
    GUI/CurveEditorDialog.cpp
    GUI/CurveEditorDialog.hpp
    GUI/CurveEditorUtils.hpp
    GUI/SmallAreaInfillFlowCompensationDialog.hpp
    GUI/wxExtensions.cpp
    GUI/wxExtensions.hpp
    GUI/SMPhysicalPrinterDialog.hpp
    GUI/SMPhysicalPrinterDialog.cpp
    GUI/SSWCP.cpp
    GUI/SSWCP.hpp
    GUI/WebSocketDebugServer.cpp
    GUI/WebSocketDebugServer.hpp
    GUI/DownloadManager.cpp
    GUI/DownloadManager.hpp
    GUI/GenericDownloadDialog.cpp
    GUI/GenericDownloadDialog.hpp
    GUI/Timelapse/TimelapseDownloadPopup.cpp
    GUI/Timelapse/TimelapseDownloadPopup.hpp
    GUI/WebPresetDialog.hpp
    GUI/WebPresetDialog.cpp
    GUI/WebSMUserLoginDialog.cpp
    GUI/WebSMUserLoginDialog.hpp
    GUI/WebDeviceDialog.cpp
    GUI/WebDeviceDialog.hpp
    GUI/WebPreprintDialog.hpp
    GUI/WebPreprintDialog.cpp
    GUI/WebUrlDialog.cpp
    GUI/WebUrlDialog.hpp
    pchheader.cpp
    pchheader.hpp
    Utils/ASCIIFolding.cpp
    Utils/ASCIIFolding.hpp
    Utils/AppUpdateCheck.cpp
    Utils/AppUpdateCheck.hpp
    Utils/AstroBox.cpp
    Utils/AstroBox.hpp
    Utils/bambu_networking.hpp
    Utils/BambuConnect.cpp
    Utils/BambuConnect.hpp
    Utils/BambuConnectStatus.cpp
    Utils/BambuConnectStatus.hpp
    Utils/BambuStudioLauncher.cpp
    Utils/BambuStudioLauncher.hpp
    Utils/BlenderLauncher.cpp
    Utils/BlenderLauncher.hpp
    Utils/ExternalEditor.cpp
    Utils/ExternalEditor.hpp
    Utils/FreeCADLauncher.cpp
    Utils/FreeCADLauncher.hpp
    Utils/InstanceRouting.hpp
    Utils/StartupWizardLogic.hpp
    Utils/ToolbarScaleLogic.hpp
    Utils/Bonjour.cpp
    Utils/Bonjour.hpp
    Utils/MeshInspect.cpp
    Utils/MeshInspect.hpp
    Utils/PaintCLI.cpp
    Utils/PaintCLI.hpp
    Utils/CalibUtils.cpp
    Utils/CalibUtils.hpp
    Utils/ColorSpaceConvert.cpp
    Utils/ColorSpaceConvert.hpp
    Utils/CrealityPrint.cpp
    Utils/CrealityPrint.hpp
    Utils/CrealityHostDiscovery.cpp
    Utils/CrealityHostDiscovery.hpp
    Utils/Duet.cpp
    Utils/Duet.hpp
    Utils/ElegooCanvas.cpp
    Utils/ElegooCanvas.hpp
    Utils/ElegooCanvasMapping.cpp
    Utils/ElegooCanvasMapping.hpp
    Utils/ElegooCanvasQuery.cpp
    Utils/ElegooCc2.cpp
    Utils/ElegooCc2.hpp
    Utils/ElegooCc2Net.cpp
    Utils/ElegooCc2Monitor.cpp
    Utils/ElegooCc2Monitor.hpp
    Utils/ElegooCc2Status.cpp
    Utils/ElegooCc2Status.hpp
    Utils/ElegooLink.cpp
    Utils/ElegooLink.hpp
    Utils/ElegooSdcp.cpp
    Utils/ElegooSdcp.hpp
    Utils/ElegooSdcpFiles.cpp
    Utils/ElegooSdcpFiles.hpp
    Utils/ElegooSdcpMonitor.cpp
    Utils/ElegooSdcpMonitor.hpp
    Utils/EmbossStyleManager.cpp
    Utils/EmbossStyleManager.hpp
    Utils/ESP3D.cpp
    Utils/ESP3D.hpp
    Utils/FileHelp.cpp
    Utils/FileHelp.hpp
    Utils/FileDecrypt.cpp
    Utils/FileDecrypt.hpp
    Utils/FixModelByWin10.cpp
    Utils/FixModelByWin10.hpp
    Utils/FlashAir.cpp
    Utils/FlashAir.hpp
    Utils/Flashforge.cpp
    Utils/Flashforge.hpp
    Utils/FlashforgeLocalApi.hpp
    Utils/FontConfigHelp.cpp
    Utils/FontConfigHelp.hpp
    Utils/Frustum.cpp
    Utils/Frustum.hpp
    Utils/HexFile.cpp
    Utils/HexFile.hpp
    Utils/Http.cpp
    Utils/Spoolman.cpp
    Utils/Spoolman.hpp
    Utils/Http.hpp
    Utils/DiscordIPC.cpp
    Utils/DiscordIPC.hpp
    Utils/DiscordPresence.cpp
    Utils/DiscordPresence.hpp
    Utils/InstanceID.cpp
    Utils/InstanceID.hpp
    Utils/LoginUserAgent.cpp
    Utils/LoginUserAgent.hpp
    Utils/HubHomeLogic.cpp
    Utils/HubHomeLogic.hpp
    Utils/HubMoonrakerThumb.cpp
    Utils/HubMoonrakerThumb.hpp
    Utils/HubMosaic.cpp
    Utils/HubMosaic.hpp
    Utils/HubPairing.cpp
    Utils/HubPairing.hpp
    Utils/HubPairingReconnect.cpp
    Utils/HubAnnounce.cpp
    Utils/HubAnnounce.hpp
    Utils/PrintersMonitor.cpp
    Utils/PrintersMonitor.hpp
    Utils/WorkList.cpp
    Utils/WorkList.hpp
    Utils/WorkListStore.cpp
    Utils/WorkListStore.hpp
    Utils/WorkListPage.cpp
    Utils/WorkListPage.hpp
    Utils/WorkListDispatch.cpp
    Utils/WorkListDispatch.hpp
    Utils/WorkListCompat.cpp
    Utils/WorkListCompat.hpp
    Utils/WorkListAuto.cpp
    Utils/WorkListAuto.hpp
    Utils/WorkListPhone.cpp
    Utils/WorkListPhone.hpp
    Utils/WorkListDispatcher.cpp
    Utils/WorkListDispatcher.hpp
    Utils/HubHandover.hpp
    Utils/PrivateHubRules.hpp
    Utils/HubQuit.hpp
    Utils/WebLoadRetry.hpp
    Utils/DevicePageLoad.hpp
    Utils/HomeTabLogic.cpp
    Utils/HomeTabLogic.hpp
    Utils/HomePluginsLogic.cpp
    Utils/HomePluginsLogic.hpp
    Utils/ThemePack.cpp
    Utils/ThemePack.hpp
    Utils/LibraryIndex.cpp
    Utils/LibraryIndex.hpp
    Utils/MeshThumbnail.cpp
    Utils/MeshThumbnail.hpp
    Utils/StepMesh.cpp
    Utils/StepMesh.hpp
    Utils/VendorConnector.cpp
    Utils/VendorConnector.hpp
    Utils/VaultProvider.cpp
    Utils/VaultProvider.hpp
    Utils/MainThreadGate.cpp
    Utils/MainThreadGate.hpp
    Utils/ServerLifetime.cpp
    Utils/ServerLifetime.hpp
    Utils/LoopbackAcceptLoop.cpp
    Utils/LoopbackAcceptLoop.hpp
    Utils/SnapmakerSilentLogin.cpp
    Utils/SnapmakerSilentLogin.hpp
    Utils/BambuSyncPolicy.cpp
    Utils/BambuSyncPolicy.hpp
    Utils/PresetSyncPolicy.hpp
    Utils/AccountProviders.cpp
    Utils/AccountProviders.hpp
    Utils/json_diff.cpp
    Utils/json_diff.hpp
    Utils/minilzo_extension.cpp
    Utils/minilzo_extension.hpp
    Utils/MKS.cpp
    Utils/MKS.hpp
    Utils/MultiAceSend.cpp
    Utils/MultiAceSend.hpp
    Utils/NetworkAgent.cpp
    Utils/NetworkAgent.hpp
    Utils/PluginLoadDiagnostics.cpp
    Utils/PluginLoadDiagnostics.hpp
    Utils/Obico.cpp
    Utils/Obico.hpp
    Utils/OctoPrint.cpp
    Utils/OctoPrint.hpp
    Utils/PresetUpdater.cpp
    Utils/PresetUpdater.hpp
    Utils/VendorInstallStamp.cpp
    Utils/VendorInstallStamp.hpp
    Utils/PrintHost.cpp
    Utils/PrintHost.hpp
    Utils/PrintHostDevices.cpp
    Utils/PrintHostDevices.hpp
    Utils/PrintHostDeviceStatus.cpp
    Utils/PrintHostDeviceStatus.hpp
    Utils/MoonrakerProgress.cpp
    Utils/MoonrakerProgress.hpp
    Utils/PrinterStorage.cpp
    Utils/PrinterStorage.hpp
    Utils/PrusaLinkStatus.cpp
    Utils/PrusaLinkStatus.hpp
    Utils/Process.cpp
    Utils/Process.hpp
    Utils/ProfileDescription.hpp
    Utils/Profile.hpp
    Utils/RaycastManager.cpp
    Utils/RaycastManager.hpp
    Utils/Repetier.cpp
    Utils/Repetier.hpp
    Utils/Serial.cpp
    Utils/Serial.hpp
    Utils/SerialMessage.hpp
    Utils/SerialMessageType.hpp
    Utils/SimplyPrint.cpp
    Utils/SimplyPrint.hpp
    Utils/TCPConsole.cpp
    Utils/TCPConsole.hpp
    Utils/TeardownJoin.hpp
    Utils/UndoRedo.cpp
    Utils/UndoRedo.hpp
    Utils/WebSocketClient.hpp
    Utils/WxFontUtils.cpp
    Utils/WxFontUtils.hpp
    Utils/MQTT.hpp
    Utils/MQTT.cpp
    Utils/MqttReconnectPolicy.hpp
    Utils/MqttLogRedact.hpp
    Utils/MqttTls.cpp
    Utils/MqttTls.hpp
    Utils/MqttWire.cpp
    Utils/MqttWire.hpp
    Utils/SystemRoots.cpp
    Utils/SystemRoots.hpp
    Utils/LogExport.cpp
    Utils/LogExport.hpp
    Utils/U1LocalFirst.cpp
    Utils/U1LocalFirst.hpp
    Utils/StatusResubscribe.cpp
    Utils/StatusResubscribe.hpp
    Utils/CameraMonitorGate.cpp
    Utils/CameraMonitorGate.hpp
    Utils/U1MoonrakerProbe.cpp
    Utils/U1MoonrakerProbe.hpp
    Utils/MoonrakerWs.cpp
    Utils/MoonrakerWs.hpp
    Utils/MoonRaker.cpp
    Utils/MoonRaker.hpp
    Utils/TimeSyncManager.cpp
    Utils/TimeSyncManager.hpp
    Utils/TimeoutMap.hpp
    Utils/WinFirewall.cpp
    Utils/WinFirewall.hpp
    Utils/BambuSetupNotice.cpp
    Utils/BambuSetupNotice.hpp
    # Last on purpose: a new source in the middle of the list reshuffles the unity batches (HomeVaults.cpp
    # and HomeVendors.cpp share file-local names and must not land in one batch).
    GUI/FavoriteFilamentsUI.cpp
    GUI/ThirdPartyFilamentMap.cpp
    GUI/ThirdPartyFilamentMap.hpp
    GUI/ThirdPartyFilamentMapPanel.cpp
    GUI/ThirdPartyFilamentMapPanel.hpp
    GUI/LayerlingPanel.cpp
    GUI/LayerlingPanel.hpp
    GUI/WorkListAddPlate.cpp
    GUI/WorkListAddPlate.hpp
    Utils/WorkListAdd.cpp
    Utils/WorkListAdd.hpp
    GUI/LayerlingBrowser.hpp
    GUI/LayerlingBrowserWin.cpp
    GUI/LayerlingBrowserGtk.cpp
    GUI/LayerlingServer.cpp
    GUI/LayerlingServer.hpp
    GUI/PresetManagerDialog.cpp
    GUI/PresetManagerDialog.hpp
    GUI/MultiAceSyncDialog.cpp
    GUI/MultiAceSyncDialog.hpp
    Utils/MultiAceLoadout.cpp
    Utils/MultiAceLoadout.hpp
    GUI/MultiAceDevicePanel.cpp
    GUI/MultiAceDevicePanel.hpp
    Utils/MultiAceDevice.cpp
    Utils/MultiAceDevice.hpp
    GUI/SkipObjects.cpp
    GUI/SkipObjects.hpp
    GUI/SlicedPlateCheck.hpp
    GUI/SkipObjectsDesk.cpp
    GUI/SkipObjectsDesk.hpp
    GUI/SkipObjectsDialog.cpp
    GUI/SkipObjectsDialog.hpp
    GUI/SkipObjectsFetch.cpp
    GUI/SkipObjectsFetch.hpp
    GUI/PretendPrinter.cpp
    GUI/PretendPrinter.hpp
    GUI/SkipObjectsSample.cpp
    GUI/SkipObjectsSample.hpp
)

add_subdirectory(GUI/DeviceTab)

# Texture-to-Multicolor dialog: only with the Assimp FBX import (see the top-level CMakeLists).
if (SLIC3R_TEXTURE_IMPORT)
    list(APPEND SLIC3R_GUI_SOURCES
            GUI/TextureImportDialog.cpp
            GUI/TextureImportDialog.hpp
        )
endif ()

if (WIN32)
    list(APPEND SLIC3R_GUI_SOURCES
            GUI/dark_mode/dark_mode.hpp
            GUI/dark_mode/IatHook.hpp
            GUI/dark_mode/UAHMenuBar.hpp
            GUI/dark_mode.hpp
            GUI/dark_mode.cpp
        )
endif ()

if (APPLE)
    list(APPEND SLIC3R_GUI_SOURCES
            Utils/RetinaHelperImpl.mm
            Utils/MacDarkMode.mm
            Utils/BambuConnectMac.mm
            GUI/RemovableDriveManagerMM.mm
            GUI/RemovableDriveManagerMM.h
            GUI/CurveEditorPanelMac.mm
            GUI/Mouse3DHandlerMac.mm
            GUI/InstanceCheckMac.mm
            GUI/InstanceCheckMac.h
            GUI/GUI_UtilsMac.mm
            GUI/ModelBrowserPanelMac.mm
            GUI/LayerlingBrowserMac.mm
            GUI/wxMediaCtrl2.mm
            GUI/wxMediaCtrl2.h
            GUI/Showcase/ShowcaseVideoMac.mm
            GUI/Mcp/MacAgentApp.hpp
            GUI/Mcp/MacAgentApp.mm
            GUI/Mcp/WindowCapture_mac.mm
        )
    FIND_LIBRARY(DISKARBITRATION_LIBRARY DiskArbitration)
else ()
    list(APPEND SLIC3R_GUI_SOURCES
            GUI/wxMediaCtrl2.cpp
            GUI/wxMediaCtrl2.h
        )
endif ()

if (UNIX AND NOT APPLE)
    list(APPEND SLIC3R_GUI_SOURCES
        GUI/Printer/gstbambusrc.c
    )
endif ()

if (EDGE_PYTHON_PLUGINS)
    list(APPEND SLIC3R_GUI_SOURCES
        plugin/PythonInterpreter.cpp
        plugin/PythonInterpreter.hpp
        plugin/EdgePythonInclude.hpp
        plugin/PythonPluginBridge.cpp
        plugin/PythonPluginBridge.hpp
        plugin/PythonPluginInterface.hpp
        plugin/PyPluginPackage.hpp
        plugin/CloudPluginService.cpp
        plugin/CloudPluginService.hpp
        plugin/PluginFsUtils.cpp
        plugin/PluginFsUtils.hpp
        plugin/PluginJsonPy.hpp
        plugin/PluginConfig.cpp
        plugin/PluginConfig.hpp
        plugin/PluginLoader.cpp
        plugin/PluginLoader.hpp
        plugin/PluginDependencyLock.cpp
        plugin/PluginDependencyLock.hpp
        plugin/PluginDescriptor.hpp
        plugin/PluginPrivatePackages.cpp
        plugin/PluginPrivatePackages.hpp
        plugin/PluginHooks.cpp
        plugin/PluginHooks.hpp
        plugin/PluginManager.cpp
        plugin/PluginManager.hpp
        plugin/PluginAuditManager.cpp
        plugin/PluginAuditManager.hpp
        plugin/PluginNetworkHosts.cpp
        plugin/PluginNetworkHosts.hpp
        plugin/PluginImportStaging.cpp
        plugin/PluginImportStaging.hpp
        plugin/PluginImportApi.cpp
        plugin/PluginImportApi.hpp
        plugin/PluginOpenApi.cpp
        plugin/PluginOpenApi.hpp
        plugin/PluginPresetWriteApi.cpp
        plugin/PluginPresetWriteApi.hpp
        plugin/PluginTrust.cpp
        plugin/PluginTrust.hpp
        plugin/PluginPreferences.cpp
        plugin/PluginPreferences.hpp
        plugin/HostedPluginImport.cpp
        plugin/HostedPluginImport.hpp
        GUI/PluginPermissionValidation.cpp
        GUI/PluginPermissionValidation.hpp
        GUI/PluginsInspectorLogic.cpp
        GUI/PluginsInspectorLogic.hpp
        GUI/PluginsInspectorDialog.cpp
        GUI/PluginsInspectorDialog.hpp
        GUI/PluginsConfigDialog.cpp
        GUI/PluginsConfigDialog.hpp
        plugin/PluginResolver.cpp
        plugin/PluginResolver.hpp
        plugin/PyPluginTrampoline.hpp
        plugin/OrcaApiVersion.hpp
        plugin/host/PluginHost.cpp
        plugin/host/PluginHost.hpp
        plugin/host/PluginHostBindings.hpp
        plugin/host/PluginHostGeometry.cpp
        plugin/host/PluginHostMesh.cpp
        plugin/host/PluginHostMesh.hpp
        plugin/host/PluginHostModel.cpp
        plugin/host/PluginHostApp.cpp
        plugin/host/PluginHostHosted.cpp
        plugin/host/PluginHostSnapshot.cpp
        plugin/host/PluginHostSnapshot.hpp
        plugin/host/PluginHostPresets.cpp
        plugin/host/PluginHostUi.cpp
        plugin/host/PluginHostUi.hpp
        plugin/host/PluginPages.cpp
        plugin/host/PluginPages.hpp
        plugin/host/PluginHostUnavailable.cpp
        plugin/host/PluginHostSlicing.cpp
        plugin/host/PluginHostLayers.cpp
        plugin/host/PluginHostLayers.hpp
        plugin/pluginTypes/script/ScriptPluginCapability.hpp
        plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp
        plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.cpp
        plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapabilityTrampoline.hpp
        GUI/PluginWarnings.cpp
        GUI/PluginWarnings.hpp
        GUI/PluginProgressDialog.cpp
        GUI/PluginProgressDialog.hpp
        GUI/PluginSource.hpp
        GUI/PluginStatus.hpp
        GUI/PluginSort.hpp
        plugin/pluginTypes/script/ScriptPluginCapability.cpp
        plugin/pluginTypes/script/ScriptPluginCapabilityTrampoline.hpp
        plugin/pluginTypes/pages/PagesPluginCapability.hpp
        plugin/pluginTypes/pages/PagesPluginCapability.cpp
        plugin/pluginTypes/pages/PagesPluginCapabilityTrampoline.hpp
        plugin/PluginPickerLogic.cpp
        plugin/PluginPickerLogic.hpp
        GUI/PluginPickerDialog.cpp
        GUI/PluginPickerDialog.hpp
        GUI/PluginPageTabs.cpp
        GUI/PluginPageTabs.hpp
        plugin/ipc/PluginIpcProtocol.hpp
        plugin/ipc/PluginIpcProtocol.cpp
        plugin/ipc/PluginIpcChannel.hpp
        plugin/ipc/PluginIpcChannel.cpp
        plugin/ipc/PluginHostProcess.hpp
        plugin/ipc/PluginHostProcess.cpp
        plugin/ipc/PluginHostRpc.hpp
        plugin/ipc/PluginHostRpc.cpp
        plugin/ipc/PluginLocalhostRelay.hpp
        plugin/ipc/PluginLocalhostRelay.cpp
        plugin/ipc/PluginLocalhostShim.cpp
        plugin/ipc/PluginOpenShim.cpp
        plugin/ipc/PluginHandoffWindow.hpp
        plugin/ipc/PluginHandoffWindow.cpp
        plugin/ipc/PluginHostClient.hpp
        plugin/ipc/PluginHostClient.cpp
        plugin/ipc/PluginHostChild.hpp
        plugin/ipc/PluginHostChild.cpp
        plugin/ipc/PluginSandbox.hpp
        plugin/ipc/PluginSandbox.cpp
        plugin/ipc/PluginSandboxPriv.hpp
        plugin/ipc/PluginSandboxLinux.cpp
        plugin/ipc/PluginSandboxWin.cpp
        plugin/ipc/PluginSandboxMac.cpp
        plugin/ipc/PluginSandboxMacSeatbelt.hpp
        Utils/BoostProcessCompat.hpp
        GUI/HomePlugins.cpp
        GUI/PluginImportDialog.cpp
        GUI/PluginImportDialog.hpp
        GUI/PluginOpenDialog.cpp
        GUI/PluginPresetWriteDialog.cpp
        GUI/PluginSandboxDialog.cpp
        GUI/PluginSandboxDialog.hpp
        GUI/PluginImportCleanup.cpp
        GUI/PluginImportCleanup.hpp
        GUI/HomePlugins.hpp
    )
endif ()

set(ORCA_UPDATER_SIG_KEY_B64 "${ORCA_UPDATER_SIG_KEY}")
string(STRIP "${ORCA_UPDATER_SIG_KEY_B64}" ORCA_UPDATER_SIG_KEY_B64)
string(REPLACE "\n" "" ORCA_UPDATER_SIG_KEY_B64 "${ORCA_UPDATER_SIG_KEY_B64}")
string(REPLACE "\r" "" ORCA_UPDATER_SIG_KEY_B64 "${ORCA_UPDATER_SIG_KEY_B64}")
string(REPLACE "\t" "" ORCA_UPDATER_SIG_KEY_B64 "${ORCA_UPDATER_SIG_KEY_B64}")
string(REPLACE " "  "" ORCA_UPDATER_SIG_KEY_B64 "${ORCA_UPDATER_SIG_KEY_B64}")

set(ORCA_UPDATER_SIG_KEY_AVAILABLE 0)
if(ORCA_UPDATER_SIG_KEY_B64)
    set(ORCA_UPDATER_SIG_KEY_AVAILABLE 1)
endif()

if(NOT DEFINED _bundled_python_root)
    set(_bundled_python_root "")
endif()
if(NOT DEFINED ORCA_BUNDLED_UV_EXECUTABLE_CONFIG)
    set(ORCA_BUNDLED_UV_EXECUTABLE_CONFIG "")
endif()

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/GeneratedConfig.hpp.in
               ${CMAKE_CURRENT_BINARY_DIR}/GeneratedConfig.hpp
               @ONLY)

add_library(libslic3r_gui STATIC ${SLIC3R_GUI_SOURCES})
# -DSLIC3R_UNITY_BUILD=ON: these sources do not survive being merged with their batch neighbours
# (duplicate file-local names or leaking macros), so they keep their own translation unit.
slic3r_unity_build(libslic3r_gui SKIP
    GUI/Jobs/InsetPermanentJob.cpp                # short file-local names (state_of); kept apart so the batches stay as they were
    GUI/Mcp/LayerShape.cpp                        # short file-local names (rounded, inside, box_json, ...)
    GUI/Mcp/UiInspector.cpp                       # ::Button, ::CheckBox and many short file-local names
    GUI/Mcp/UiRefs.cpp                            # upstream's file as it is; its file-local names stay its own
    GUI/Mcp/WindowCapture.cpp                     # includes windows.h for PrintWindow; short file-local names
    GUI/Mcp/Tools/HeldTools.cpp                   # short file-local names (refuse, given_paths, ...)
    GUI/Mcp/Tools/ObjectTools.cpp                 # short file-local names (objects_json, selected_objects)
    GUI/Mcp/Tools/PlateTools.cpp                  # short file-local names (plate_json, filament_density, pause)
    GUI/Mcp/Tools/PresetTools.cpp                 # short file-local names (preset_type, selection_json, unsaved_edits)
    GUI/Mcp/Tools/PreviewTools.cpp                # short file-local names (commands_json, sliced_plate, ...)
    GUI/Mcp/Tools/ProjectTools.cpp                # includes windows.h for GetDriveTypeW; short file-local names
    GUI/Mcp/Tools/ReachTools.cpp                  # short file-local names (tab_name, page_json, plate_index)
    GUI/Mcp/Tools/SceneTools.cpp                  # short file-local names (objects_arg, make_shape_mesh, ...)
    GUI/Mcp/Tools/HeightRangeTools.cpp            # short file-local names (ranges_json, find_range, ...)
    GUI/Mcp/Tools/ExportTools.cpp                 # short file-local names (mcp_out_dir, plate_for_export, ...)
    GUI/Mcp/Tools/CanvasTools.cpp                 # short file-local names (Run, Resolved, handles_json, ...)
    GUI/Mcp/Tools/WebTools.cpp                    # short file-local names (view_json, page_secret, Pending, ...)
    GUI/Mcp/Tools/PaintingTools.cpp               # short file-local names (paint_all, paint_height_band, ...)
    GUI/AMSDryCtrlDialog.cpp                      # file-scope using namespace AmsDrying leaks into neighbours
    GUI/AuxiliaryDataViewModel.cpp                # s_default_folders / count clash
    GUI/BindDialog.cpp                            # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/FileArchiveDialog.cpp                     # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/calib_dlg.cpp                             # file-local names clash
    GUI/CalibrationWizard.cpp                     # NA_STR also in CalibrationWizardCaliPage.cpp
    GUI/ConfigWizard.cpp                          # _MSW_DARK_MODE from a neighbour's GUI_App.hpp pulls a missing header
    GUI/dark_mode.cpp                             # GDI Polygon vs Slic3r::Polygon
    GUI/FcmProvider.cpp                           # T_CONNECT/T_MAX also in ApnsProvider.cpp
    GUI/HostedProvider.cpp                        # T_CONNECT/T_MAX/trim also in ApnsProvider.cpp/AppPush.cpp
    GUI/FilamentGroupDialog.cpp                   # DRAG_PREFIX also in DualNozzleSliceDialog.cpp
    GUI/GUI_ObjectList.cpp                        # printer_technology()/filaments_count() defined by a neighbour too
    GUI/Gizmos/GLGizmoBrimEars.cpp                # HOVER_COLOR clash
    GUI/Gizmos/GLGizmoEmboss.cpp                  # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    GUI/Gizmos/GLGizmoMeshBoolean.cpp             # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    GUI/CodeEmbossDialog.cpp                      # CFG_SECTION also in other dialogs
    GUI/SimpleShapeDialog.cpp                     # filament_label() also in CodeEmbossDialog.cpp
    GUI/ImageTraceDialog.cpp                      # file-local preview helpers with common names
    GUI/ImageToObjectDialog.cpp                   # file-local preview helpers, as ImageTraceDialog.cpp
    GUI/Gizmos/GLGizmoSVG.cpp                     # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    GUI/GLCanvas3D.cpp                            # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    GUI/SettingsPageTabs.cpp                      # short file-local names (themed, colours); kept apart so the batches stay as they were
    GUI/ImGuiWrapper.cpp                          # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    GUI/IMSlider.cpp                              # needs IMGUI_DEFINE_MATH_OPERATORS before the first imgui.h
    plugin/PythonInterpreter.cpp
    plugin/PythonPluginBridge.cpp
    plugin/CloudPluginService.cpp
    plugin/PluginFsUtils.cpp
    plugin/PluginConfig.cpp
    plugin/PluginLoader.cpp
    plugin/PluginPrivatePackages.cpp              # file-local helpers like PluginDependencyLock.cpp's
    plugin/PluginHooks.cpp
    plugin/PluginManager.cpp
    plugin/PluginAuditManager.cpp
    plugin/PluginNetworkHosts.cpp                 # winsock2.h must come before any <windows.h>
    plugin/PluginImportStaging.cpp                # windows.h with WIN32_LEAN_AND_MEAN before anything else
    plugin/PluginImportApi.cpp                    # file-local helpers next to PluginImportStaging.cpp's
    GUI/PluginImportDialog.cpp                    # namespace alias pi and file-local helpers
    GUI/PluginOpenDialog.cpp                      # namespace alias po and file-local helpers; windows.h
    plugin/PluginOpenApi.cpp                      # file-local utf8_of / lower like PluginImportStaging.cpp
    plugin/PluginPresetWriteApi.cpp               # file-local g_mutex / take_rate_slot like PluginOpenApi.cpp
    GUI/PluginPresetWriteDialog.cpp               # namespace alias pp, question_parent() like PluginOpenDialog.cpp
    GUI/PluginImportCleanup.cpp                   # windows.h and file-local statics like ZipCleanup.cpp's
    plugin/PluginTrust.cpp
    plugin/HostedPluginImport.cpp
    GUI/PluginPermissionValidation.cpp
    GUI/PluginsInspectorLogic.cpp
    GUI/PluginsInspectorDialog.cpp
    GUI/PluginsConfigDialog.cpp
    plugin/PluginResolver.cpp
    plugin/host/PluginHost.cpp
    plugin/host/PluginHostGeometry.cpp
    plugin/host/PluginHostMesh.cpp
    plugin/host/PluginHostModel.cpp
    plugin/host/PluginHostApp.cpp
    plugin/host/PluginHostHosted.cpp
    plugin/host/PluginHostSnapshot.cpp
    plugin/host/PluginHostPresets.cpp
    plugin/host/PluginHostUi.cpp
    plugin/host/PluginHostUnavailable.cpp
    plugin/host/PluginHostSlicing.cpp
    plugin/host/PluginHostLayers.cpp
    plugin/host/PluginPages.cpp                   # file-local View / g_views
    GUI/PluginPageTabs.cpp                        # file-local helpers next to the plugin GUI files
    plugin/pluginTypes/script/ScriptPluginCapability.cpp
    plugin/pluginTypes/pages/PagesPluginCapability.cpp
    plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.cpp
    plugin/PluginPickerLogic.cpp
    GUI/PluginPickerDialog.cpp
    plugin/ipc/PluginIpcProtocol.cpp
    plugin/ipc/PluginIpcChannel.cpp
    plugin/ipc/PluginHostProcess.cpp
    plugin/ipc/PluginHostRpc.cpp
    plugin/ipc/PluginLocalhostRelay.cpp
    plugin/ipc/PluginLocalhostShim.cpp
    plugin/ipc/PluginOpenShim.cpp
    plugin/ipc/PluginHandoffWindow.cpp            # windows.h with its own macros, wct.h / tlhelp32.h
    plugin/ipc/PluginHostClient.cpp
    plugin/ipc/PluginHostChild.cpp
    plugin/ipc/PluginSandbox.cpp
    plugin/ipc/PluginSandboxLinux.cpp
    plugin/ipc/PluginSandboxWin.cpp
    plugin/ipc/PluginSandboxMac.cpp
    GUI/PluginWarnings.cpp
    GUI/PluginProgressDialog.cpp
    GUI/Jobs/SendJob.cpp                          # message strings also defined in PrintJob.cpp
    GUI/MsgDialog.cpp                             # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/OptionsGroup.cpp                          # titleWidth clash
    GUI/RecenterDialog.cpp                        # #define BORDER leaks into neighbours
    GUI/RemeshDialog.cpp                          # CFG_* constants also in RoundDialog.cpp / FillBedDialog.cpp
    GUI/RoundDialog.cpp                           # CFG_* constants also in RemeshDialog.cpp / FillBedDialog.cpp
    GUI/SelectMachinePop.cpp                      # EVT_* definitions also in SelectMachine.cpp
    GUI/SendToPrinter.cpp                         # file-local names clash with SelectMachine.cpp
    GUI/SliceBakeDialog.cpp                       # CFG_SECTION also in QuadRemeshDialog.cpp
    GUI/SliceInfoPanel.cpp                        # file-local names clash
    GUI/SupportGroupsDialog.cpp                   # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/TabButton.cpp                             # TAB_BUTTON_* colours clash
    GUI/WipeTowerDialog.cpp                       # #define style leaks into neighbours
    GUI/TextureImportDialog.cpp                   # large Texture-to-Multicolor dialog; keep out of unity batches
    GUI/QuadRemeshDialog.cpp                      # CFG_* constants also in RemeshDialog.cpp / FillBedDialog.cpp
    GUI/ScaleToVolumeDialog.cpp                   # CFG_SECTION / mm_str() also in FillBedDialog.cpp
    GUI/filamentsync/PlaterPreview.cpp            # g_* style constants also in filamentsync/FilamentColorMapBox.cpp
    GUI/SelectMachine.cpp                         # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/filamentsync/SyncFilamentColorDialog.cpp  # g_* style constants also in FilamentColorMapBox.cpp
    Utils/FixModelByWin10.cpp                     # a neighbour's using namespace std makes WinRT's byte ambiguous
    GUI/SendMultiMachinePage.cpp                  # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/DeviceTab/uiDeviceUpdateVersion.cpp       # #define VERSION_STR breaks paho's async_client.h in neighbours
    Utils/Bonjour.cpp                             # optional becomes ambiguous (std vs boost) after a neighbour's using-directive
    Utils/HubAnnounce.cpp                         # windows.h with its own macros; file-local names (api, s_current)
    Utils/MqttTls.cpp                             # Boost.Asio needs winsock2.h before any neighbour's windows.h; OpenSSL
    Utils/SystemRoots.cpp                         # wincrypt.h redefines names OpenSSL has
    Utils/HubPairingReconnect.cpp                 # file-local OpenSSL helpers (EcKey, hmac_sha256) also in WebPush.cpp
    GUI/BitmapCache.cpp                           # defines NANOSVG(RAST)_IMPLEMENTATION before its include
    GUI/GLTexture.cpp                             # defines STB_DXT_IMPLEMENTATION before its include
    GUI/IconManager.cpp                           # defines STB_RECT_PACK_IMPLEMENTATION before its include
    GUI/Search.cpp                                # defines FTS_FUZZY_MATCH_IMPLEMENTATION before its include
    GUI/DualNozzleSliceDialog.cpp                 # namespace-scope using namespace DualNozzleSync
    GUI/HomeVaults.cpp                            # lower/read_file/write_atomic/LIST_LIMIT also in HomeVendors.cpp
    GUI/HomePlugins.cpp                           # namespace-scope using json / fs also in HomeVendors.cpp
    GUI/DualNozzleState.cpp                       # namespace-scope using namespace DualNozzleSync
    GUI/Gizmos/GLGizmoCut.cpp                     # namespace-scope using namespace Geometry
    GUI/Gizmos/GLGizmosCommon.cpp                 # namespace-scope using-directives for the gizmo data objects
    GUI/UntrustedSettingsGuard.cpp                # namespace-scope using namespace Slic3r::untrusted
    GUI/CustomModelsMenu.cpp                      # file-local helpers with generic names (menu_label, add_item, ...)
    GUI/ModelBrowserPanel.cpp                     # WRL/WebView2 COM headers; namespace-scope using-directive
    GUI/LayerlingBrowserWin.cpp                   # WRL/WebView2 COM headers; namespace-scope using-declarations
    GUI/LayerlingBrowserGtk.cpp                   # declares WebKitGTK functions itself, as Widgets/WebView.cpp does
    GUI/LayerlingPanel.cpp                        # file-local helpers with generic names (cfg, downloads_folder, ...)
    GUI/LayerlingServer.cpp                       # file-local helpers with generic names (utf8_of, path_of, handle)
    GUI/Jobs/CreateFontStyleImagesJob.cpp         # namespace-scope using namespace Emboss
    GUI/Jobs/EmbossJob.cpp                        # namespace-scope using namespace Emboss
    GUI/TextLines.cpp                             # namespace-scope using namespace Emboss
    Utils/EmbossStyleManager.cpp                  # namespace-scope using namespace Emboss
    GUI/WebUserLoginDialog.cpp                    # file-scope using namespace std
    GUI/WebSMUserLoginDialog.cpp                  # file-scope using namespace std
    Utils/json_diff.cpp                           # file-scope using namespace std
    Utils/NetworkAgent.cpp                        # file-scope using namespace BBL
    GUI/GUI_App.cpp                               # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/Widgets/CheckBox.cpp                      # ::CheckBox vs GUI::CheckBox (Field.hpp) under neighbours' using-directives
    GUI/CalibrationWizardPresetPage.cpp           # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/CalibrationWizardSavePage.cpp             # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/CreatePresetsDialog.cpp                   # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/MultiTaskManagerPage.cpp                  # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/OG_CustomCtrl.cpp                         # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/PhysicalPrinterDialog.cpp                 # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/Plater.cpp                                # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/PrintHostDialogs.cpp                      # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/PrintOptionsDialog.cpp                    # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/ReleaseNote.cpp                           # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/SMPhysicalPrinterDialog.cpp               # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/UnsavedChangesDialog.cpp                  # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/FlashForge/PrintDevLocalFileDlg.cpp       # uses ::CheckBox, a neighbour's Field.hpp brings GUI::CheckBox
    GUI/Selection.cpp                             # CGAL must come before OCCT's Handle() macro (Model.hpp -> STEP.hpp)
    Utils/StepMesh.cpp                            # OCCT's Handle() macro breaks CGAL headers in neighbours
    GUI/GLToolbar.cpp                             # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/GUI_Preview.cpp                           # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/Showcase/ShowcaseView.cpp                 # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/Showcase/ShowcaseRenderer.cpp             # glad + ImGui + wx image headers; file-local GL helpers
    GUI/Showcase/ShowcaseTextures.cpp             # glad before wx image headers, like ShowcaseRenderer.cpp
    GUI/Showcase/ShowcaseViewVideo.cpp            # file-local helpers (seconds_text, spin_lights) with common names
    GUI/Showcase/ShowcaseViewPath.cpp             # file-local helpers (showcase_read_text, showcase_box)
    GUI/Showcase/ShowcaseHdriDialog.cpp           # file-local hdri_* helpers; Http (curl) next to wx headers
    GUI/Showcase/ShowcaseBlenderExport.cpp        # file-local sbx_* helpers; wx image streams next to GL headers
    GUI/MainFrame.cpp                             # wx/glcanvas.h before glad; Windows shell headers vs UserNotification
    GUI/Mouse3DController.cpp                     # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/NotificationManager.cpp                   # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/OpenGLManager.cpp                         # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/Gizmos/GLGizmosManager.cpp                # includes wx/glcanvas.h (GL/gl.h) before a neighbour's glad
    GUI/MediaFilePanel.cpp                        # Windows shell headers declare UserNotification (clashes with UserNotification.hpp)
    GUI/FirewallCheckDialog.cpp                   # Windows shell headers; ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/BambuSetupNoticeDialog.cpp                # ::CheckBox vs GUI::CheckBox (Field.hpp)
    Utils/WinFirewall.cpp                         # windows.h + netfw.h (COM) ahead of neighbours' headers
    GUI/ZipCleanup.cpp                            # <windows.h> for the background thread priority
    GUI/wxMediaCtrl2.cpp                          # Windows shell headers declare UserNotification (clashes with UserNotification.hpp)
    GUI/Widgets/WebView.cpp                       # Windows shell headers declare UserNotification (clashes with UserNotification.hpp)
    GUI/AMSSetting.cpp                            # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/Calibration.cpp                           # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/ApplyTransformDialog.cpp                  # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/CloneDialog.cpp                           # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/FillBedDialog.cpp                         # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/HeightPatternDialog.cpp                   # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/MediaPlayCtrl.cpp                         # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/ParamsPanel.cpp                           # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/Preferences.cpp                           # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/Tab.cpp                                   # ::CheckBox vs GUI::CheckBox (Field.hpp)
    GUI/AMSMaterialsSetting.cpp                   # ::CheckBox members vs GUI::CheckBox (Field.hpp)
    GUI/AmsMappingPopup.cpp                       # ::CheckBox members vs GUI::CheckBox (Field.hpp)
    GUI/ThirdPartyFilamentMapPanel.cpp            # includes AmsMappingPopup.hpp (::CheckBox vs GUI::CheckBox)
    GUI/CalibrationWizardPage.cpp                 # ::CheckBox members vs GUI::CheckBox (Field.hpp)
    GUI/ExtrusionCalibration.cpp                  # ::CheckBox members vs GUI::CheckBox (Field.hpp)
)
if (MSVC AND SLIC3R_MSVC_Z7 AND SLIC3R_UNITY_BUILD)
    # A unity build repeats the debug info of the shared headers once per batch instead of once per
    # source file, and /Zc:inline leaves unreferenced inline functions and data out of the objects
    # (the linker's /OPT:REF drops them from the binaries anyway). Together they keep this /Z7
    # library under the 4 GB static-library limit, so it stays cacheable: 4.3 GB without /Zc:inline,
    # 3.9 GB with it at 8 sources per batch, 3.4 GB at -DSLIC3R_UNITY_BUILD_BATCH_SIZE=16 (use that).
    # By 2026-10-24 the code had grown it back to 4.09 GB (LNK1248), so the end of this file also
    # splits the library in two (libslic3r_gui_part2) for this configuration.
    target_compile_options(libslic3r_gui PRIVATE /Zc:inline)
elseif (MSVC AND SLIC3R_MSVC_Z7)
    # With /Z7 the debug info embedded in this library pushes it past the 4 GB static-library limit
    # (LNK1248), so this one target keeps /Zi and the real compiler (bypassing any CLToolExe cache wrapper).
    target_compile_options(libslic3r_gui PRIVATE /Zi)
    get_filename_component(_slic3r_gui_cl_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set_property(TARGET libslic3r_gui PROPERTY VS_GLOBAL_CLToolExe "cl.exe")
    set_property(TARGET libslic3r_gui PROPERTY VS_GLOBAL_CLToolPath "${_slic3r_gui_cl_dir}")
endif ()
target_include_directories(libslic3r_gui PRIVATE Utils ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(libslic3r_gui paho-mqttpp3-static)

target_include_directories(libslic3r_gui PRIVATE ${PAHO_MQTT_CPP_PATH}/include)

target_include_directories(libslic3r_gui PRIVATE ${PAHO_MQTT_C_PATH}/src)

if (WIN32)
    target_include_directories(libslic3r_gui SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../deps/WebView2/include)
    target_link_libraries(libslic3r_gui Advapi32)
    if (EDGE_PYTHON_PLUGINS)
        target_link_libraries(libslic3r_gui userenv)
    endif ()
endif()

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SLIC3R_GUI_SOURCES})

encoding_check(libslic3r_gui)

find_package(libnoise REQUIRED)
target_link_libraries(libslic3r_gui libslic3r libslic3r_automation cereal::cereal imgui imguizmo minilzo libvgcode glad OpenGL::GL hidapi mdns ${wxWidgets_LIBRARIES} glfw libcurl OpenSSL::SSL OpenSSL::Crypto noise::noise)
if (EDGE_PYTHON_PLUGINS)
    target_link_libraries(libslic3r_gui pybind11::embed)
    target_compile_definitions(libslic3r_gui PUBLIC EDGE_PYTHON_PLUGINS)

    add_executable(edge-plugin-host plugin/ipc/PluginHostMain.cpp)
    # libslic3r_gui pulls GUI_App, which calls crash-reporter and version wrappers that live
    # in the app executable rather than the library. Match Snapmaker_Orca / slic3rutils_tests.
    target_sources(edge-plugin-host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../sentry_wrapper/SentryWrapper.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../sentry_wrapper/SentryScrub.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../bury_cfg/bury_point.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../common_func/common_func.cpp)
    target_include_directories(edge-plugin-host PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/..
        ${wxWidgets_INCLUDE_DIRS})
    target_compile_definitions(edge-plugin-host PRIVATE ${wxWidgets_DEFINITIONS} EDGE_PYTHON_PLUGINS)
    target_link_libraries(edge-plugin-host libslic3r_gui libslic3r pybind11::embed)
    if (APPLE)
        target_link_options(edge-plugin-host PRIVATE "LINKER:-rpath,@executable_path/python/lib")
        target_link_libraries(edge-plugin-host "-framework IOKit" "-framework CoreFoundation")
    elseif (UNIX AND NOT WIN32)
        # BUILD_RPATH: next to the binary in the build tree / AppImage.
        # INSTALL_RPATH: FHS/Flatpak helper in bindir with libpython at $prefix/libpython,
        # and the non-FHS layout that install() places at $prefix/python.
        set_target_properties(edge-plugin-host PROPERTIES
            BUILD_RPATH "$ORIGIN/python/lib;$ORIGIN/../lib/python/lib"
            INSTALL_RPATH "$ORIGIN/../libpython/lib;$ORIGIN/../python/lib")
        get_property(_edge_plugin_host_install_rpath TARGET edge-plugin-host PROPERTY INSTALL_RPATH)
        if (NOT _edge_plugin_host_install_rpath MATCHES "libpython")
            message(FATAL_ERROR "edge-plugin-host INSTALL_RPATH must include $ORIGIN/../libpython/lib")
        endif ()
    endif ()
    if (WIN32)
        target_sources(edge-plugin-host PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../dev-utils/BaseException.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../dev-utils/StackWalker.cpp)
        target_compile_definitions(edge-plugin-host PRIVATE BURY_EXPORTS)
    endif ()
    if (MSVC)
        target_link_libraries(edge-plugin-host Setupapi.lib userenv.lib)
    endif ()
    # Copy next to the app whenever this helper rebuilds. POST_BUILD must live here;
    # CMake rejects attaching it from src/CMakeLists.txt. Do not put
    # $<TARGET_FILE_DIR:Snapmaker_Orca> in this custom command: that genex adds a
    # target dependency and cycles with add_dependencies(Snapmaker_Orca edge-plugin-host).
    # Evaluate the destination at generate time into a per-config script instead.
    set(_copy_helper_script "${CMAKE_CURRENT_BINARY_DIR}/copy_edge_plugin_host-$<CONFIG>.cmake")
    set(_copy_helper_content "
execute_process(COMMAND \"${CMAKE_COMMAND}\" -E make_directory \"$<TARGET_FILE_DIR:Snapmaker_Orca>\")
execute_process(COMMAND \"${CMAKE_COMMAND}\" -E copy_if_different
  \"$<TARGET_FILE:edge-plugin-host>\"
  \"$<TARGET_FILE_DIR:Snapmaker_Orca>/$<TARGET_FILE_NAME:edge-plugin-host>\")
")
    if (APPLE)
        string(APPEND _copy_helper_content "
execute_process(COMMAND sh -c \"codesign --force --sign - --entitlements '${CMAKE_SOURCE_DIR}/scripts/edge-plugin-host.entitlements' '$<TARGET_FILE_DIR:Snapmaker_Orca>/$<TARGET_FILE_NAME:edge-plugin-host>' 2>/dev/null || true\")
")
    endif ()
    file(GENERATE OUTPUT "${_copy_helper_script}" CONTENT "${_copy_helper_content}")
    add_custom_command(TARGET edge-plugin-host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -P "${_copy_helper_script}"
        COMMENT "Copying edge-plugin-host next to EdgeSlicer"
        VERBATIM)
endif ()

if (MSVC)
    target_link_libraries(libslic3r_gui Setupapi.lib)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    FIND_LIBRARY(WAYLAND_SERVER_LIBRARIES NAMES wayland-server)
    FIND_LIBRARY(WAYLAND_EGL_LIBRARIES    NAMES wayland-egl)
    FIND_LIBRARY(WAYLAND_CLIENT_LIBRARIES NAMES wayland-client)
    find_package(CURL REQUIRED)
    target_link_libraries(libslic3r_gui
        OpenGL::EGL
        ${DBUS_LIBRARIES}
        ${WAYLAND_SERVER_LIBRARIES}
        ${WAYLAND_EGL_LIBRARIES}
        ${WAYLAND_CLIENT_LIBRARIES}
        ${CURL_LIBRARIES}
    )
elseif (APPLE)
    target_link_libraries(libslic3r_gui ${DISKARBITRATION_LIBRARY} "-framework Security"
        # Showcase S4: the Mac's video encoder (ShowcaseVideoMac.mm).
        "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo")
endif()

if (SLIC3R_STATIC)
    # FIXME: This was previously exported by wx-config but the wxWidgets
    # cmake build forgets this and the build fails in debug mode (or on raspberry release)
    target_compile_definitions(libslic3r_gui PUBLIC -DwxDEBUG_LEVEL=0)
endif()

if (SPNAV_LIB)
    target_link_libraries(libslic3r_gui ${SPNAV_LIB})
endif()

if (SLIC3R_STATIC AND NOT SLIC3R_STATIC_EXCLUDE_CURL)
    if (UNIX AND NOT APPLE)
        # Linux historically: Http::tls_global_init() points the bundled OpenSSL at a
        # distro CA bundle (the deps prefix has no cert.pem). Windows uses the system store.
        target_compile_definitions(libslic3r_gui PRIVATE OPENSSL_CERT_OVERRIDE)
    elseif (APPLE AND EDGE_PYTHON_PLUGINS)
        # macOS only when the plugin runtime is on: the default-OFF Mac static build must
        # compile Http.cpp exactly as before (no CurlGlobalInit CA override).
        target_compile_definitions(libslic3r_gui PRIVATE OPENSSL_CERT_OVERRIDE)
    endif ()
endif ()

if (SLIC3R_PCH AND NOT SLIC3R_SYNTAXONLY)
    add_precompiled_header(libslic3r_gui pchheader.hpp FORCEINCLUDE)
elseif (SLIC3R_UNITY_BUILD AND MSVC)
    # A unity build without the PCH (a compiler cache cannot cache /Yc /Yu compiles) still starts
    # every translation unit with pchheader.hpp, so the batches see the same Windows macros and
    # include order as the PCH build instead of whatever their first source happened to include.
    target_compile_options(libslic3r_gui PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/FI${CMAKE_CURRENT_SOURCE_DIR}/pchheader.hpp>")
endif ()

# We need to implement some hacks for wxWidgets and touch the underlying GTK
# layer and sub-libraries. This forces us to use the include locations and
# link these libraries.
if (UNIX AND NOT APPLE)
    find_package(PkgConfig REQUIRED)
    find_package(GTK${SLIC3R_GTK} REQUIRED)
    pkg_check_modules(LIBSECRET REQUIRED libsecret-1)
    # Direct webkit_* (WebView.cpp) and XInitThreads() (Snapmaker_Orca.cpp)
    # need a link on every Linux build, not only Flatpak (Orca #13135 + #15972).
    # Prefer 4.1 then 4.0, matching wxWidgets (configure.ac and
    # build/cmake/init.cmake: find_package(WEBKIT2 4.1) then 4.0). Distro
    # scripts still install 4.0 on Ubuntu 22.04 / Debian 12 / Fedora.
    pkg_search_module(webkit2gtk REQUIRED webkit2gtk-4.1 webkit2gtk-4.0)
    if (webkit2gtk_MODULE_NAME)
        set(_slic3r_webkit_mod "${webkit2gtk_MODULE_NAME}")
    elseif (webkit2gtk_LIBRARIES MATCHES "webkit2gtk-4\\.1" OR webkit2gtk_INCLUDE_DIRS MATCHES "webkitgtk-4\\.1")
        set(_slic3r_webkit_mod "webkit2gtk-4.1")
    else()
        set(_slic3r_webkit_mod "webkit2gtk-4.0")
    endif()
    message(STATUS "libslic3r_gui: using ${_slic3r_webkit_mod} ${webkit2gtk_VERSION}")

    # Best-effort ABI check. Static wx-config --libs lists webkit2gtk-4.x; shared
    # wx (Flatpak) and some cmake-built wx trees do not, so a miss is not a mismatch.
    set(_slic3r_wx_webkit_mod "")
    if (wxWidgets_LIBRARIES MATCHES "webkit2gtk-4\\.1")
        set(_slic3r_wx_webkit_mod "webkit2gtk-4.1")
    elseif (wxWidgets_LIBRARIES MATCHES "webkit2gtk-4\\.0")
        set(_slic3r_wx_webkit_mod "webkit2gtk-4.0")
    elseif (wxWidgets_CONFIG_EXECUTABLE)
        execute_process(
            COMMAND ${wxWidgets_CONFIG_EXECUTABLE} --libs webview
            OUTPUT_VARIABLE _slic3r_wx_webview_libs
            ERROR_QUIET
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if (_slic3r_wx_webview_libs MATCHES "webkit2gtk-4\\.1")
            set(_slic3r_wx_webkit_mod "webkit2gtk-4.1")
        elseif (_slic3r_wx_webview_libs MATCHES "webkit2gtk-4\\.0")
            set(_slic3r_wx_webkit_mod "webkit2gtk-4.0")
        endif()
    endif()
    if (_slic3r_wx_webkit_mod AND NOT _slic3r_wx_webkit_mod STREQUAL _slic3r_webkit_mod)
        message(WARNING
            "libslic3r_gui is linking ${_slic3r_webkit_mod} but wxWidgets appears to have been built against ${_slic3r_wx_webkit_mod}. "
            "Mixing WebKitGTK ABIs in one process is undefined.")
    endif()

    find_package(X11 REQUIRED)
    target_include_directories(libslic3r_gui SYSTEM PRIVATE ${GTK${SLIC3R_GTK}_INCLUDE_DIRS} ${LIBSECRET_INCLUDE_DIRS} ${webkit2gtk_INCLUDE_DIRS} ${X11_INCLUDE_DIR})
    target_link_libraries(libslic3r_gui ${GTK${SLIC3R_GTK}_LIBRARIES} fontconfig ${LIBSECRET_LIBRARIES} ${webkit2gtk_LIBRARIES} ${X11_LIBRARIES})


    # We add GStreamer for bambu:/// support.
    pkg_check_modules(GSTREAMER REQUIRED gstreamer-1.0)
    pkg_check_modules(GST_BASE REQUIRED gstreamer-base-1.0)
    target_link_libraries(libslic3r_gui ${GSTREAMER_LIBRARIES} ${GST_BASE_LIBRARIES})
    target_include_directories(libslic3r_gui SYSTEM PRIVATE ${GSTREAMER_INCLUDE_DIRS} ${GST_BASE_INCLUDE_DIRS})
endif ()

# Add a definition so that we can tell we are compiling slic3r.
target_compile_definitions(libslic3r_gui PRIVATE SLIC3R_CURRENTLY_COMPILING_GUI_MODULE)

# Discord Rich Presence application id override (empty keeps EdgeSlicer's own id).
if (SLIC3R_DISCORD_APP_ID)
    target_compile_definitions(libslic3r_gui PRIVATE SLIC3R_DISCORD_APP_ID="${SLIC3R_DISCORD_APP_ID}")
endif ()

# Sentry crash reporting integration
if (SLIC3R_SENTRY)
    target_compile_definitions(libslic3r_gui PUBLIC SLIC3R_SENTRY)
    target_link_libraries(libslic3r_gui sentry::sentry)
endif()

# /Z7 unity builds without the PCH (the compiler-cache configuration of the agent build VM; CI,
# release and Visual Studio builds use /Zi and never take this branch): the debug info embedded in
# every object put libslic3r_gui.lib over the 4 GB static-library limit (LNK1248, 4.09 GB on
# 2026-10-24). Move the second half of the C++ sources into a second static library. The split
# point is a unity-batch boundary, so every batch keeps exactly the neighbours it has in
# the one-library build. The part copies libslic3r_gui's include directories, definitions and
# options, and the two link each other (a static-library cycle, which CMake repeats on the link
# line), so consumers still link only libslic3r_gui. This must stay the last libslic3r_gui setting.
if (MSVC AND SLIC3R_MSVC_Z7 AND SLIC3R_UNITY_BUILD AND NOT SLIC3R_PCH)
    get_target_property(_gui_all libslic3r_gui SOURCES)
    # Balance the two libraries by estimated size: a source with its own translation unit (a SKIP
    # source) weighs 8, a batched source 1 (on 2026-10-24 an own-TU object averaged 26 MB, a 16-source
    # batch 52 MB). The split goes at the first batch boundary that reaches half the total weight.
    set(_gui_total 0)
    foreach (_s IN LISTS _gui_all)
        if (_s MATCHES "\\.cpp$")
            get_source_file_property(_skip "${_s}" SKIP_UNITY_BUILD_INCLUSION)
            if (_skip)
                math(EXPR _gui_total "${_gui_total} + 8")
            else ()
                math(EXPR _gui_total "${_gui_total} + 1")
            endif ()
        endif ()
    endforeach ()
    set(_gui_split -1)
    set(_gui_weight 0)
    set(_gui_seen 0)
    foreach (_s IN LISTS _gui_all)
        if (NOT _s MATCHES "\\.cpp$")
            continue ()
        endif ()
        get_source_file_property(_skip "${_s}" SKIP_UNITY_BUILD_INCLUSION)
        if (_skip)
            math(EXPR _gui_weight "${_gui_weight} + 8")
        else ()
            math(EXPR _gui_at_boundary "${_gui_seen} % ${SLIC3R_UNITY_BUILD_BATCH_SIZE}")
            math(EXPR _gui_twice "${_gui_weight} * 2")
            if (_gui_split LESS 0 AND _gui_at_boundary EQUAL 0 AND _gui_seen GREATER 0 AND NOT _gui_twice LESS _gui_total)
                set(_gui_split ${_gui_seen})
            endif ()
            math(EXPR _gui_weight "${_gui_weight} + 1")
            math(EXPR _gui_seen "${_gui_seen} + 1")
        endif ()
    endforeach ()
    if (_gui_split LESS 0)
        set(_gui_split ${_gui_seen})
    endif ()
    set(_gui_keep "")
    set(_gui_part2 "")
    set(_gui_seen 0)
    foreach (_s IN LISTS _gui_all)
        if (NOT _s MATCHES "\\.cpp$")
            list(APPEND _gui_keep "${_s}")
            continue ()
        endif ()
        if (_gui_seen LESS _gui_split)
            list(APPEND _gui_keep "${_s}")
        else ()
            list(APPEND _gui_part2 "${_s}")
        endif ()
        get_source_file_property(_skip "${_s}" SKIP_UNITY_BUILD_INCLUSION)
        if (NOT _skip)
            math(EXPR _gui_seen "${_gui_seen} + 1")
        endif ()
    endforeach ()
    list(LENGTH _gui_part2 _gui_part2_n)
endif ()
if (MSVC AND SLIC3R_MSVC_Z7 AND SLIC3R_UNITY_BUILD AND NOT SLIC3R_PCH AND _gui_part2_n GREATER 0)
    message(STATUS "libslic3r_gui: /Z7 unity build, ${_gui_part2_n} sources moved to libslic3r_gui_part2 (4 GB .lib limit)")
    set_property(TARGET libslic3r_gui PROPERTY SOURCES ${_gui_keep})
    add_library(libslic3r_gui_part2 STATIC ${_gui_part2})
    slic3r_unity_build(libslic3r_gui_part2)
    target_include_directories(libslic3r_gui_part2 PRIVATE $<TARGET_PROPERTY:libslic3r_gui,INCLUDE_DIRECTORIES>)
    target_compile_definitions(libslic3r_gui_part2 PRIVATE $<TARGET_PROPERTY:libslic3r_gui,COMPILE_DEFINITIONS>)
    target_compile_options(libslic3r_gui_part2 PRIVATE $<TARGET_PROPERTY:libslic3r_gui,COMPILE_OPTIONS>)
    target_link_libraries(libslic3r_gui_part2 libslic3r_gui)
    target_link_libraries(libslic3r_gui libslic3r_gui_part2)
endif ()