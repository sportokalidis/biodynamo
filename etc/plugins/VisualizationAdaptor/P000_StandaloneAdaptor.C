void P000_StandaloneAdaptor()
{
  gPluginMgr->AddHandler("VisualizationAdaptor", "standalone",
                        "bdm::StandaloneAdaptor", "VisualizationAdaptor",
                        "StandaloneAdaptor()");
}
