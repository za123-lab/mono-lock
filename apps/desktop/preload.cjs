const { contextBridge, ipcRenderer } = require("electron");
const api = Object.fromEntries(
  ["state","inspect","importBoard","choose","start","stop","open","quit","min","max","hide","switch","confirm"]
    .map(key => [key, value => ipcRenderer.invoke(key,value)])
);
api.watch = callback => {
  for (const key of ["section","maximized","confirm-stop"])
    ipcRenderer.on(key,(_event,value)=>callback(key,value));
};
contextBridge.exposeInMainWorld("mono",api);
