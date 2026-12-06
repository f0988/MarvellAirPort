const fs=require('fs'),https=require('https');
const files={
 'cmd.h':'cmd.h','sta_cmdresp.c':'sta_cmdresp.c','sta_event.c':'sta_event.c','init.c':'init.c','decl.h':'decl.h','main.c':'main.c'
};
for(const k of Object.keys(files)){
  https.get('https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/'+files[k],{headers:{'user-agent':'research'}},r=>{
    if(r.statusCode!==200){fs.writeFileSync('_src/status.txt',(k+' -> '+r.statusCode+'\n'),{flag:'a'});r.resume();return;}
    const b=[];r.on('data',c=>b.push(c));r.on('end',()=>{fs.writeFileSync('_src/'+k,Buffer.concat(b));console.log(k,Buffer.concat(b).length);});
  }).on('error',e=>fs.writeFileSync('_src/status.txt',(k+' ERR '+e.message+'\n'),{flag:'a'}));
}
