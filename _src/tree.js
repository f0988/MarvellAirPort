const https=require('https'),fs=require('fs');
https.get('https://api.github.com/repos/torvalds/linux/contents/drivers/net/wireless/marvell/mwifiex?ref=master',{headers:{'user-agent':'research'}},r=>{
 const b=[];r.on('data',c=>b.push(c));r.on('end',()=>{try{const a=JSON.parse(Buffer.concat(b).toString());fs.writeFileSync('_src/tree.txt',a.map(x=>x.name+' '+x.size).join('\n'));}catch(e){fs.writeFileSync('_src/tree.txt','ERR '+Buffer.concat(b).toString().slice(0,300));}});
}).on('error',e=>fs.writeFileSync('_src/tree.txt','ERR '+e.message));
