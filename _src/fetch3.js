const fs=require('fs'),https=require('https');
const names=['cmdevt.c','ioctl.h','pcie_quirks.c','pcie_quirks.h','txrx.c','11n_aggr.c','join.c','sta_tx.c','util.c','11n.c'];
let i=0;
function go(){ if(i>=names.length) return; const k=names[i++];
 https.get('https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/'+k,{headers:{'user-agent':'research'}},r=>{
  if(r.statusCode!==200){fs.writeFileSync('_src/status.txt',(k+' -> '+r.statusCode+'\n'),{flag:'a'});r.resume();go();return;}
  const b=[];r.on('data',c=>b.push(c));r.on('end',()=>{fs.writeFileSync('_src/'+k,Buffer.concat(b));console.log(k,Buffer.concat(b).length);go();});
 }).on('error',e=>{fs.writeFileSync('_src/status.txt',(k+' ERR '+e.message+'\n'),{flag:'a'});go();});
}
go();
