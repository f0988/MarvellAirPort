const fs=require('fs'),https=require('https');
const files={
 'pcie.c':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/pcie.c',
 'pcie.h':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/pcie.h',
 'fw.h':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/fw.h',
 'cmdev.h':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/cmdev.h',
 'main.h':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/main.h',
 'scan.c':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/scan.c',
 'sta_cmd.c':'https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/sta_cmd.c',
 'notes.md':'https://raw.githubusercontent.com/samjay22/MarvellW8897/main/docs/MWIFIEX_PCIE_BRINGUP_SOURCE_NOTES.md',
 'host.cpp':'https://raw.githubusercontent.com/samjay22/MarvellW8897/main/Contents/MacOS/MarvellW8897MlanHost.cpp'
};
let n=0;const keys=Object.keys(files);
for(const k of keys){
  https.get(files[k],{headers:{'user-agent':'research'}},r=>{
    if(r.statusCode!==200){fs.writeFileSync('_src/status.txt',(k+' -> '+r.statusCode+'\n'),{flag:'a'});r.resume();return;}
    const b=[];r.on('data',c=>b.push(c));r.on('end',()=>{fs.writeFileSync('_src/'+k,Buffer.concat(b));console.log(k,Buffer.concat(b).length);});
  }).on('error',e=>fs.writeFileSync('_src/status.txt',(k+' ERR '+e.message+'\n'),{flag:'a'}));
}
