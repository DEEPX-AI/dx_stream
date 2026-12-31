// MSI custom action (windows/dxstream.wxs). No [ ] in the text: the record template is formatted.
var v = Session.Property("USERGSTPLUGINPATH").replace(/^#%?/, "");
var r = Session.Installer.CreateRecord(0);
r.StringData(0) = "Your user environment variable GST_PLUGIN_PATH (" + v + ") hides the system GST_PLUGIN_PATH, " +
  "so GStreamer does not find the DX-Stream plugins. Remove it (System Properties > Environment Variables > User variables) " +
  "or add " + Session.Property("INSTALLFOLDER") + "lib\\gstreamer-1.0 to it, then open a new terminal.";
Session.Message(0x02000000, r);
