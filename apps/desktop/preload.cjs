const { contextBridge, ipcRenderer } = require("electron");
contextBridge.exposeInMainWorld("mono", Object.fromEntries(
  ["state","choose","start","stop","open","quit"].map(key => [key, value => ipcRenderer.invoke(key,value)])
));
